// ManagedThread on POSIX hosts (hosted/managed_thread_backend.hpp): Linux
// (glibc, musl), macOS, FreeBSD and Haiku, with the host differences as
// #if branches (the registers of a signal's context, a thread's CPU time).
//
// The range is one anonymous mapping without access (mmap PROT_NONE);
// commit is mprotect read-write, decommit maps fresh pages without access
// over the range (MAP_FIXED), which returns the pages and keeps the
// reservation, as stx_minmallocpp's POSIX decommit does
// (minmallocpp_os_posix.cpp).
//
// A run is a joinable pthread with STXlib's stack size, joined by its reap
// (reap, below). Its start routine
// is the root: it records sigsetjmp's buffer in the slot and calls the
// entry under it; a preempt or a crash siglongjmps back to it, skipping the
// content's frames without unwinding them, and the routine then runs the
// root's cleanup and returns, so the thread ends normally and the host
// frees its stack. Each run has a signal stack in its slot (sigaltstack),
// so a stack overflow's SIGSEGV is taken too.
//
// The preempt signal is SIGURG (as Go's runtime chose for the same job: a
// signal no program relies on for its default action, which is to ignore
// it). The handler records the program counter, the stack pointer and a
// frame-pointer walk of the run's stack. It jumps to the root only when
// the run is inside a system call's SafeRegion (core: take_preempt), at a
// safe point (managed_slot.hpp, "Safe points only"): the interrupted
// instruction is then in a system call STXlib issued, with no lock held.
// Anywhere else it returns, and the run goes on until it reaches a safe
// point. A signal for a thread that is not a run goes to the handler
// installed before ours.
//
// siglongjmp out of a signal handler: POSIX allows it, and the jump is
// taken only at a safe point. The skipped frames are STXlib's region and
// the content's below it, which the root never returns to.
//
// A crash is no safe point (the faulting code may hold a host lock): the
// handler abandons the run (core: abandon_crash) and parks the thread for
// the process's life, on its signal stack.
//
// The supervisor's calls: pthread_kill (async-signal-safe, POSIX.1-2008
// 2.4.3) and the CPU clock read take no lock a run can hold. pthread_kill
// is sent only inside the slot's signalling count, while the run has not
// reached its root (managed_slot.hpp, the Dekker pair), so it never names
// a thread that has ended.

#include "hosted/managed_thread_backend.hpp"

#include "core/managed_runtime.hpp"
#include "core/managed_slot.hpp"
#include "hosted/atomic_wait_backend.hpp"
#include "state/state.hpp"
#include "stxlib/detail/cancellation.hpp"

#include <atomic>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
// std-rules: allow(setjmp) the root is reached by a jump: a preempted or crashed run's frames are skipped, not unwound (this file only)
#include <setjmp.h>
#include <signal.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
// ucontext_t only: the signal handler's third argument, read for the
// interrupted registers; none of the ucontext routines is used (the run's
// root is reached with sigsetjmp and siglongjmp). <ucontext.h> declares
// those routines and macOS refuses it without _XOPEN_SOURCE, so the type
// comes from <sys/ucontext.h> where it lives alone, and from <signal.h>
// (included above) elsewhere.
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__linux__)
#include <sys/ucontext.h>
#endif

#if defined(__APPLE__)
#include <mach/mach.h>
#include <mach/thread_act.h>
#elif defined(__HAIKU__)
#include <OS.h>
#endif

namespace stxlib::managed_backend {

namespace {

constexpr int preempt_signal = SIGURG;
constexpr int crash_signals[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE};

// What the family keeps in Slot::backend.
struct Words final {
    pthread_t thread;
    // 1 once reap has joined the thread (only the slot's freeing hold's
    // holder reads or writes it; start clears it).
    u32 joined;
    // The exit mark's key (arm_exit_mark), for its destructor passes.
    pthread_key_t exit_key;
    sigjmp_buf root;
    int wake_read;
    int wake_write;
};

static_assert(sizeof(Words) <= sizeof(managed::Slot::backend), "the POSIX words fit the slot's backend words");

Words& words_of(managed::Slot& slot) noexcept {
    Words& result = *reinterpret_cast<Words*>(slot.backend);
    return result;
}

// The handlers installed before ours, a write-once memo (AGENTS.md, "Hard
// boundaries"): written by install_handlers in the one module that made the
// registry (the registry's compare-exchange), before any run starts, and
// read only by this module's handlers, which are the ones installed.
constinit struct sigaction previous_preempt{};
constinit struct sigaction previous_crash[sizeof(crash_signals) / sizeof(crash_signals[0])]{};

struct Registers final {
    uptr pc;
    uptr sp;
    uptr frame;
};

Registers registers_of(void* const context) noexcept {
    Registers result{0, 0, 0};
    if (context == nullptr) return result;
    const ucontext_t& uc = *static_cast<const ucontext_t*>(context);
#if defined(__linux__) && defined(__x86_64__)
    result.pc = static_cast<uptr>(uc.uc_mcontext.gregs[REG_RIP]);
    result.sp = static_cast<uptr>(uc.uc_mcontext.gregs[REG_RSP]);
    result.frame = static_cast<uptr>(uc.uc_mcontext.gregs[REG_RBP]);
#elif defined(__linux__) && defined(__aarch64__)
    result.pc = static_cast<uptr>(uc.uc_mcontext.pc);
    result.sp = static_cast<uptr>(uc.uc_mcontext.sp);
    result.frame = static_cast<uptr>(uc.uc_mcontext.regs[29]);
#elif defined(__APPLE__) && defined(__x86_64__)
    result.pc = static_cast<uptr>((*uc.uc_mcontext).__ss.__rip);
    result.sp = static_cast<uptr>((*uc.uc_mcontext).__ss.__rsp);
    result.frame = static_cast<uptr>((*uc.uc_mcontext).__ss.__rbp);
#elif defined(__APPLE__) && defined(__aarch64__)
    result.pc = static_cast<uptr>(__darwin_arm_thread_state64_get_pc((*uc.uc_mcontext).__ss));
    result.sp = static_cast<uptr>(__darwin_arm_thread_state64_get_sp((*uc.uc_mcontext).__ss));
    result.frame = static_cast<uptr>(__darwin_arm_thread_state64_get_fp((*uc.uc_mcontext).__ss));
#elif defined(__FreeBSD__) && defined(__x86_64__)
    result.pc = static_cast<uptr>(uc.uc_mcontext.mc_rip);
    result.sp = static_cast<uptr>(uc.uc_mcontext.mc_rsp);
    result.frame = static_cast<uptr>(uc.uc_mcontext.mc_rbp);
#elif defined(__FreeBSD__) && defined(__aarch64__)
    result.pc = static_cast<uptr>(uc.uc_mcontext.mc_gpregs.gp_elr);
    result.sp = static_cast<uptr>(uc.uc_mcontext.mc_gpregs.gp_sp);
    result.frame = static_cast<uptr>(uc.uc_mcontext.mc_gpregs.gp_x[29]);
#elif defined(__HAIKU__) && defined(__x86_64__)
    result.pc = static_cast<uptr>(uc.uc_mcontext.rip);
    result.sp = static_cast<uptr>(uc.uc_mcontext.rsp);
    result.frame = static_cast<uptr>(uc.uc_mcontext.rbp);
#else
    static_cast<void>(uc);
#endif
    return result;
}

// The calling thread's run, the tombstone, or null (state.hpp,
// ThreadFlags::managed).
void* anchor_slot() noexcept {
    void* const result = state::current_flags().managed;
    return result;
}

void chain(const struct sigaction& previous, const int signal_number, siginfo_t* const info, void* const context) {
    if ((previous.sa_flags & SA_SIGINFO) != 0 && previous.sa_sigaction != nullptr) {
        previous.sa_sigaction(signal_number, info, context);
        return;
    }
    if (previous.sa_handler == SIG_IGN || previous.sa_handler == SIG_DFL) return;
    previous.sa_handler(signal_number);
}

[[noreturn]] void park() noexcept {
    sigset_t none;
    sigfillset(&none);
    for (;;) static_cast<void>(sigsuspend(&none));
}

void on_preempt(const int signal_number, siginfo_t* const info, void* const context) {
    const int saved = errno;
    void* const held = anchor_slot();
    if (held == nullptr || held == managed::tombstone()) {
        chain(previous_preempt, signal_number, info, context);
        errno = saved;
        return;
    }
    managed::Slot& slot = *static_cast<managed::Slot*>(held);
    const Registers at = registers_of(context);
    // std-rules: allow(setjmp) a preempt jumps to the run's root, skipping its frames by design
    if (managed::take_preempt(slot, at.pc, at.sp, at.frame)) siglongjmp(words_of(slot).root, 1);
    errno = saved;
}

usize crash_index(const int signal_number) noexcept {
    for (usize index = 0; index < sizeof(crash_signals) / sizeof(crash_signals[0]); ++index) {
        if (crash_signals[index] == signal_number) return index;
    }
    return 0;
}

void on_crash(const int signal_number, siginfo_t* const info, void* const context) {
    void* const held = anchor_slot();
    // A crash in the thread's teardown after its reclaim (a foreign
    // thread_local destructor touching the arena): the thread stops here.
    if (held == managed::tombstone()) park();
    const usize index = crash_index(signal_number);
    if (held != nullptr) {
        managed::Slot& slot = *static_cast<managed::Slot*>(held);
        const Registers at = registers_of(context);
        const uptr address = info != nullptr ? reinterpret_cast<uptr>((*info).si_addr) : 0;
        if (managed::abandon_crash(slot, signal_number, address, at.pc, at.sp)) park();
    }
    // Not a run's, or a crash inside STXlib's runtime: the handler before
    // ours decides, or the default action ends the process when the fault
    // repeats on return.
    if ((previous_crash[index].sa_flags & SA_SIGINFO) != 0 && previous_crash[index].sa_sigaction != nullptr) {
        previous_crash[index].sa_sigaction(signal_number, info, context);
        return;
    }
    static_cast<void>(sigaction(signal_number, &previous_crash[index], nullptr));
}

// The run's exit mark (managed_thread.hpp, await_end; Slot::thread_gone):
// a key whose destructor re-arms it (sets it to the slot again) on every
// destructor pass up to the last, and only then marks the thread gone
// (core: mark_gone), so the mark comes after every other key destructor of
// the thread that finishes in an earlier pass. POSIX gives no portable
// test for "no other key of the thread still holds a value", so the
// destructor does not stop sooner: it re-arms through every pass but the
// last. The pass count is one STXlib constant on every host: 4, POSIX's
// minimum for PTHREAD_DESTRUCTOR_ITERATIONS (_POSIX_THREAD_DESTRUCTOR_ITERATIONS
// is 4 by the standard) and the value glibc, musl, macOS and FreeBSD use. A
// host that runs more passes leaves more after the mark (the gap
// managed_thread.hpp admits, wider); one that ran fewer would leave its
// runs unmarked, so only their owners join them. In a glibc
// ThreadSanitizer build the mark comes one pass early: the sanitizer's own
// key, made before this one, ends the thread's sanitizer state in the last
// pass, and an instrumented destructor run after it faults
// (thread_exit_posix.cpp says the same of STXlib's own hook).
constexpr u32 exit_passes = 4;
#if defined(__has_feature)
#if __has_feature(thread_sanitizer) && defined(__GLIBC__)
#define STXLIB_MANAGED_EXIT_MARK_EARLY 1
#endif
#endif
#if defined(__SANITIZE_THREAD__) && defined(__GLIBC__) && !defined(STXLIB_MANAGED_EXIT_MARK_EARLY)
#define STXLIB_MANAGED_EXIT_MARK_EARLY 1
#endif
#if defined(STXLIB_MANAGED_EXIT_MARK_EARLY)
constexpr u32 mark_pass = exit_passes - 1;
#else
constexpr u32 mark_pass = exit_passes;
#endif

extern "C" void exit_pass(void* const value) {
    managed::Slot& slot = *static_cast<managed::Slot*>(value);
    const u32 pass = slot.exit_passes.fetch_add(1, std::memory_order_relaxed) + 1;
    if (pass < mark_pass && pthread_setspecific(words_of(slot).exit_key, value) == 0) return;
    managed::mark_gone(slot);
}

// On the run's thread at its start: the process's one key (stxlib_state's
// ProcessState, made at instantiation, so the same in every module),
// copied into the slot's words for the destructor passes. Armed, the mark
// is the key's; else (the host refused the set) the root's leave marks
// the thread.
void arm_exit_mark(managed::Slot& slot) noexcept {
    const state::ProcessState& process = state::current_process();
    if (process.managed_exit_key_made.load(std::memory_order_acquire) == 0) return;
    const pthread_key_t key = static_cast<pthread_key_t>(process.managed_exit_key.load(std::memory_order_relaxed));
    words_of(slot).exit_key = key;
    if (pthread_setspecific(key, &slot) == 0) slot.gone_at_exit = 1;
}

void* start_routine(void* const argument) {
    managed::Slot& slot = *static_cast<managed::Slot*>(argument);
    Words& words = words_of(slot);
    // The thread handle is the creator's to store (start, below): the
    // supervisor reads it only once the slot is live, after start returns.
    arm_exit_mark(slot);
    stack_t alternate{};
    alternate.ss_sp = reinterpret_cast<void*>(reinterpret_cast<uptr>(&slot) + static_cast<uptr>(managed::control_bytes));
    alternate.ss_size = static_cast<size_t>(managed::stack_bytes);
    alternate.ss_flags = 0;
    static_cast<void>(sigaltstack(&alternate, nullptr));
    sigset_t ours;
    sigemptyset(&ours);
    sigaddset(&ours, preempt_signal);
    for (const int crash : crash_signals) sigaddset(&ours, crash);
    static_cast<void>(pthread_sigmask(SIG_UNBLOCK, &ours, nullptr));
    // std-rules: allow(setjmp) the run's root: the target a preempt or crash jumps back to
    if (sigsetjmp(words.root, 1) == 0) {
        run_slot(slot);
    } else {
        managed::root(slot);
    }
    return nullptr;
}

} // namespace

void* reserve(const u64 bytes, const u64 alignment, ForeignCode& failure) noexcept {
    const size_t span = static_cast<size_t>(bytes + alignment);
    int flags = MAP_PRIVATE | MAP_ANON;
#if defined(MAP_NORESERVE)
    flags |= MAP_NORESERVE;
#endif
    void* const mapped = mmap(nullptr, span, PROT_NONE, flags, -1, 0);
    if (mapped == MAP_FAILED) {
        failure = ForeignCode::of(ForeignFamily::posix_errno, errno);
        return nullptr;
    }
    const uptr start = reinterpret_cast<uptr>(mapped);
    const uptr aligned = (start + static_cast<uptr>(alignment) - 1) & ~(static_cast<uptr>(alignment) - 1);
    if (aligned > start) static_cast<void>(munmap(mapped, aligned - start));
    const uptr end = start + span;
    const uptr kept_end = aligned + static_cast<uptr>(bytes);
    if (end > kept_end) static_cast<void>(munmap(reinterpret_cast<void*>(kept_end), end - kept_end));
    return reinterpret_cast<void*>(aligned);
}

bool commit(void* const address, const u64 bytes) noexcept {
    const bool result = mprotect(address, static_cast<size_t>(bytes), PROT_READ | PROT_WRITE) == 0;
    return result;
}

void decommit(void* const address, const u64 bytes) noexcept {
    int flags = MAP_PRIVATE | MAP_ANON | MAP_FIXED;
#if defined(MAP_NORESERVE)
    flags |= MAP_NORESERVE;
#endif
    static_cast<void>(mmap(address, static_cast<size_t>(bytes), PROT_NONE, flags, -1, 0));
}

u64 page_bytes() noexcept {
    const long reported = sysconf(_SC_PAGESIZE);
    const u64 result = reported > 0 ? static_cast<u64>(reported) : 4096;
    return result;
}

// The key once for the process: instantiation is serialised
// (managed_instantiating), and a key made by an earlier, refused
// instantiation is kept.
bool make_exit_mark(ForeignCode& failure) noexcept {
    state::ProcessState& process = state::current_process();
    if (process.managed_exit_key_made.load(std::memory_order_acquire) != 0) return true;
    pthread_key_t key{};
    const int made = pthread_key_create(&key, &exit_pass);
    if (made != 0) {
        failure = ForeignCode::of(ForeignFamily::posix_errno, made);
        return false;
    }
    process.managed_exit_key.store(static_cast<u64>(key), std::memory_order_relaxed);
    process.managed_exit_key_made.store(1, std::memory_order_release);
    return true;
}

bool install_handlers(ForeignCode& failure) noexcept {
    struct sigaction preempt{};
    preempt.sa_sigaction = &on_preempt;
    preempt.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESTART;
    sigemptyset(&preempt.sa_mask);
    if (sigaction(preempt_signal, &preempt, &previous_preempt) != 0) {
        failure = ForeignCode::of(ForeignFamily::posix_errno, errno);
        return false;
    }
    struct sigaction crash{};
    crash.sa_sigaction = &on_crash;
    crash.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&crash.sa_mask);
    sigaddset(&crash.sa_mask, preempt_signal);
    for (usize index = 0; index < sizeof(crash_signals) / sizeof(crash_signals[0]); ++index) {
        if (sigaction(crash_signals[index], &crash, &previous_crash[index]) != 0) {
            failure = ForeignCode::of(ForeignFamily::posix_errno, errno);
            return false;
        }
    }
    return true;
}

bool start(managed::Slot& slot, const usize stack_bytes, ForeignCode& failure) noexcept {
    pthread_attr_t attributes;
    int error = pthread_attr_init(&attributes);
    if (error == 0) error = pthread_attr_setstacksize(&attributes, stack_bytes);
    // Joinable, the default: the join is the reap (reap, below).
    pthread_t thread{};
    if (error == 0) error = pthread_create(&thread, &attributes, &start_routine, &slot);
    static_cast<void>(pthread_attr_destroy(&attributes));
    if (error != 0) {
        failure = ForeignCode::of(ForeignFamily::posix_errno, error);
        return false;
    }
    words_of(slot).thread = thread;
    words_of(slot).joined = 0;
    return true;
}

PreemptStep preempt(managed::Slot& slot) noexcept {
    const int error = pthread_kill(words_of(slot).thread, preempt_signal);
    if (error == 0) return PreemptStep::sent;
    if (error == ESRCH) return PreemptStep::gone;
    return PreemptStep::refused;
}

Duration cpu_time(managed::Slot& slot) noexcept {
    const pthread_t thread = words_of(slot).thread;
#if defined(__APPLE__)
    thread_basic_info_data_t information{};
    mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
    const mach_port_t port = pthread_mach_thread_np(thread);
    if (thread_info(port, THREAD_BASIC_INFO, reinterpret_cast<thread_info_t>(&information), &count) != KERN_SUCCESS) {
        return Duration{};
    }
    const i64 micros = static_cast<i64>(information.user_time.seconds + information.system_time.seconds) * 1000000 +
                       information.user_time.microseconds + information.system_time.microseconds;
    return Duration::microseconds(micros);
#elif defined(__HAIKU__)
    thread_info information{};
    if (get_thread_info(get_pthread_thread_id(thread), &information) != B_OK) return Duration{};
    return Duration::microseconds(static_cast<i64>(information.user_time + information.kernel_time));
#else
    clockid_t clock{};
    if (pthread_getcpuclockid(thread, &clock) != 0) return Duration{};
    timespec now{};
    if (clock_gettime(clock, &now) != 0) return Duration{};
    return Duration::nanoseconds(static_cast<i64>(now.tv_sec) * 1000000000 + static_cast<i64>(now.tv_nsec));
#endif
}

// The join, the host's own report of the thread's end. A thread not yet
// marked gone (its exit mark: every key destructor but the last pass's is
// behind it) is not joined here, so the supervisor and a start never wait
// on content: the join waits only for the rest of the exit (the last
// pass's other key destructors, the C library's own teardown). The join is
// a cancellation point: cancellation stays off across it (the caller holds
// the slot's freeing hold). A join the host refuses (the thread no longer
// joinable) leaves nothing to wait for.
bool reap(managed::Slot& slot) noexcept {
    Words& words = words_of(slot);
    if (words.joined != 0) return true;
    if (__atomic_load_n(&slot.thread_gone, __ATOMIC_ACQUIRE) == 0) return false;
    {
        const detail::CancellationHold no_cancel;
        // stxc-wait: join stop then join: the thread's root is done and its exit mark set (thread_gone, read above), so only the rest of its exit is left
        static_cast<void>(pthread_join(words.thread, nullptr));
    }
    words.joined = 1;
    return true;
}

// Timed (an owner on a ManagedThread): one host wait on thread_gone (a
// wake, a signal or the interval ends it), so the owner meets its safe
// point after each, and reap joins once the mark is set. Untimed (an owner
// on any other thread): the join itself, mark or no mark, since the owner
// waits on its own run anyway.
bool await_gone(managed::Slot& slot, const bool timed, const Duration interval) noexcept {
    if (timed) {
        if (__atomic_load_n(&slot.thread_gone, __ATOMIC_ACQUIRE) == 0) {
            static_cast<void>(atomic_wait_backend::wait(&slot.thread_gone, 0U, true, interval));
        }
        const bool result = __atomic_load_n(&slot.thread_gone, __ATOMIC_ACQUIRE) != 0;
        return result;
    }
    Words& words = words_of(slot);
    if (words.joined == 0) {
        const detail::CancellationHold no_cancel;
        // stxc-wait: join stop then join: the owner's own run, whose root is done (await_end waited for its end first)
        static_cast<void>(pthread_join(words.thread, nullptr));
        words.joined = 1;
    }
    return true;
}

// std-rules: allow(setjmp) entering the root from the run: its frames are skipped by design
void enter_root(managed::Slot& slot) noexcept { siglongjmp(words_of(slot).root, 1); }

void end_thread() noexcept { pthread_exit(nullptr); }

void leaving(managed::Slot& slot) noexcept {
    static_cast<void>(slot);
    stack_t disabled{};
    disabled.ss_flags = SS_DISABLE;
    static_cast<void>(sigaltstack(&disabled, nullptr));
}

void close_ledger_entry(const u8 kind, const u64 value, const u64 extent) noexcept {
    switch (static_cast<managed::LedgerKind>(kind)) {
    case managed::LedgerKind::descriptor:
    case managed::LedgerKind::socket:
        static_cast<void>(close(static_cast<int>(value)));
        return;
    case managed::LedgerKind::mapping:
        static_cast<void>(munmap(reinterpret_cast<void*>(static_cast<uptr>(value)), static_cast<size_t>(extent)));
        return;
    case managed::LedgerKind::child:
        // Ended; STXlib's reaping of children collects its status.
        static_cast<void>(kill(static_cast<pid_t>(value), SIGKILL));
        return;
    }
}

bool make_condemn_wake(managed::Slot& slot) noexcept {
    int ends[2] = {-1, -1};
    if (pipe(ends) != 0) return false;
    for (const int end : ends) {
        static_cast<void>(fcntl(end, F_SETFD, FD_CLOEXEC));
        static_cast<void>(fcntl(end, F_SETFL, fcntl(end, F_GETFL) | O_NONBLOCK));
    }
#if defined(F_SETNOSIGPIPE)
    // Belt and braces where the host has it (Darwin): a write that met a
    // closed reader fails with EPIPE instead of raising SIGPIPE. The core
    // already never writes once the release began (Slot::wake_signallers).
    static_cast<void>(fcntl(ends[1], F_SETNOSIGPIPE, 1));
#endif
    Words& words = words_of(slot);
    words.wake_read = ends[0];
    words.wake_write = ends[1];
    slot.wake.store(ends[0], std::memory_order_release);
    return true;
}

// Called only while the wake is open (the core's signal_wake): the read end
// is the run's and is closed only by release_condemn_wake, after this
// returned, so the write never meets a closed reader.
void signal_condemn_wake(managed::Slot& slot) noexcept {
    const unsigned char byte = 1;
    // stxc-wait: peer never blocks: the condemn pipe is O_NONBLOCK (make_condemn_wake), and a full pipe already holds a wake
    static_cast<void>(write(words_of(slot).wake_write, &byte, 1));
}

// Called once, after the core marked the wake closed and no signal is in
// progress (release_wake).
void release_condemn_wake(managed::Slot& slot) noexcept {
    Words& words = words_of(slot);
    static_cast<void>(close(words.wake_read));
    static_cast<void>(close(words.wake_write));
}

void sleep_for(const Duration interval) noexcept {
    const i64 total = interval.count_nanoseconds();
    timespec wanted{.tv_sec = static_cast<time_t>(total / 1000000000), .tv_nsec = static_cast<long>(total % 1000000000)};
    timespec left{};
    while (nanosleep(&wanted, &left) != 0 && errno == EINTR) wanted = left;
}

} // namespace stxlib::managed_backend
