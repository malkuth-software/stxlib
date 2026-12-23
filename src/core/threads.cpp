// Threads and synchronization (include/stxlib/threads.hpp) over the
// family's thread module (hosted/thread_backend.hpp). Ported from
// stx_auxlib's src/hosted/threads.cpp at b6e330a: the same identities,
// lifetime rules and once algorithm, with the host calls moved to the
// family modules and the identity state moved to stxlib_state. Owner
// decision D11 = b on top: STXlib's stack sizes, lock checks in check
// builds (STXLIB_LOCK_CHECKS), and predicate waits.

#include "stxlib/threads.hpp"

#include "stxlib/detail/cancellation.hpp"

#include "core/managed_runtime.hpp"
#include "core/threads_ic_checks.hpp"
#include "hosted/host.hpp"
#include "hosted/thread_backend.hpp"
#include "hosted/trace/wait.hpp"
#include "state/state.hpp"
#include "stxlib/fail_fast.hpp"
#include "stxlib/memory.hpp"
#include "stxlib/require.hpp"
#include "stxlib/thread_records.hpp"
#include "stxlib/tracing_marks.hpp"
#include "stxlib/types.hpp"
#include "stxlib/view.hpp"

#include <atomic>
#include <new>

namespace stxlib {

namespace {

static_assert(sizeof(Mutex) >= thread_backend::storage_bytes && alignof(Mutex) >= thread_backend::storage_alignment,
              "Mutex storage is smaller than the backend's");
static_assert(sizeof(ConditionVariable) >= thread_backend::storage_bytes &&
                  alignof(ConditionVariable) >= thread_backend::storage_alignment,
              "ConditionVariable storage is smaller than the backend's");

[[noreturn]] void identities_exhausted() noexcept {
    const ErrorRecord record =
        ErrorRecord::make(ErrorKind::limit_exceeded, "stxlib.threads.identity",
                          ErrorDetail{.message = "every thread identity has been issued"});
    fail_fast(record);
}

static_assert((state::last_issued_identity & managed::broken_mutex_mark) == 0 &&
                  state::last_issued_identity + 1 == managed::broken_mutex_mark,
              "every identity the issuer gives leaves the broken mark's bit clear");

// Issues the next identity from the process-wide issuer, or 0 when
// last_issued_identity (2^63 - 1) have been issued (house style, section 3:
// refuse, never wrap).
u64 issue_identity() noexcept {
    std::atomic<u64>& last = state::current_process().last_thread_identity;
    u64 value = last.load(std::memory_order_relaxed);
    for (;;) {
        if (value >= state::last_issued_identity) return 0;
        if (last.compare_exchange_weak(value, value + 1, std::memory_order_relaxed)) break;
    }
    const u64 result = value + 1;
    return result;
}

} // namespace

STXLIB_UNTRACED ThreadIdentity current_thread_t::operator()() const noexcept {
    state::ThreadFlags& thread = state::current_flags();
    if (thread.thread_identity == 0) {
        const u64 issued = issue_identity();
        if (issued == 0) identities_exhausted();
        thread.thread_identity = issued;
    }
    const ThreadIdentity result = ThreadIdentity::from_value(thread.thread_identity);
    return result;
}

// Both sleeps end only once IntervalTime has reached the deadline: a host
// sleep may end early (a Windows sleep is capped below 49.7 days).
void sleep_for_t::operator()(const Duration interval) const noexcept {
    if (interval <= Duration::nanoseconds(0)) return;
    sleep_until(IntervalTime::now().after(interval));
}

namespace {

// A run's sleep is cut into slices of this, so a host that cannot
// interrupt it (Windows, the web) still meets a condemn within one.
constexpr Duration managed_sleep_slice = Duration::milliseconds(10);

} // namespace

// On a ManagedThread the sleep is a safe region (managed_runtime.hpp): a
// condemned run is taken at a slice's end, or by the POSIX preempt inside
// the host's sleep.
void sleep_until_t::operator()(const IntervalTime deadline) const noexcept {
    const managed::SafeRegion region(managed::SafeRegion::Kind::system_call);
    const bool sliced = managed::current_slot() != nullptr;
    for (;;) {
        const IntervalTime now = IntervalTime::now();
        if (!(now < deadline)) return;
        Duration left = deadline.since(now);
        if (sliced && managed_sleep_slice < left) left = managed_sleep_slice;
        {
            const trace::WaitScope waiting{};
            thread_backend::sleep_for(left);
        }
        if (sliced) managed::yield_if_condemned();
    }
}

void yield_thread_t::operator()() const noexcept { host::yield_thread(); }

u32 processor_count_t::operator()() const noexcept {
    const u32 reported = thread_backend::processor_count();
    if (reported == 0) return 1;
    return reported;
}

u32 thread_pool_limit_t::operator()() const noexcept {
    const u32 result = thread_backend::thread_pool_limit();
    return result;
}

bool lock_checks_enabled_t::operator()() const noexcept {
#if defined(STXLIB_LOCK_CHECKS)
    return true;
#else
    return false;
#endif
}

// ---- Mutex and ConditionVariable ---------------------------------------------

namespace {

// A lock misuse: fail fast (D11). RecursiveMutex reports in every build;
// Mutex in check builds.
[[noreturn]] void lock_defect(const TextView message) noexcept {
    const ErrorRecord record =
        ErrorRecord::make(ErrorKind::internal_failure, "stxlib.threads.lock", ErrorDetail{.message = message});
    fail_fast(record);
}

#if defined(STXLIB_LOCK_CHECKS)

// owner_ is written by the holder and read by any thread that locks, so it
// is accessed atomically; a reader compares it with its own identity, which
// only it ever stores.
// The broken mark (the top bit) is not part of the holder and survives
// every owner change: only mark_whole clears it.
u64 owner_of(u64& owner) noexcept {
    const u64 word = std::atomic_ref<u64>(owner).load(std::memory_order_relaxed);
    const u64 result = word & ~managed::broken_mutex_mark;
    return result;
}

void set_owner(u64& owner, const u64 value) noexcept {
    const u64 word = std::atomic_ref<u64>(owner).load(std::memory_order_relaxed);
    const u64 kept = word & managed::broken_mutex_mark;
    std::atomic_ref<u64>(owner).store(kept | value, std::memory_order_relaxed);
}

// Before taking the lock: the caller must not hold it already.
u64 check_not_held(u64& owner) noexcept {
    const u64 caller = current_thread().value();
    if (owner_of(owner) == caller) lock_defect("a thread locked a Mutex it already holds");
    return caller;
}

// Before releasing the lock: the caller must hold it.
void check_held(u64& owner) noexcept {
    if (owner_of(owner) != current_thread().value()) lock_defect("a thread unlocked a Mutex it does not hold");
}

#endif

void require_predicate(const WaitPredicate predicate) noexcept {
    STXLIB_REQUIRE(predicate != nullptr, "ConditionVariable: a wait needs a predicate");
}

// A ManagedThread's crash left this Mutex torn (managed_runtime.hpp,
// broken_mutex_mark), and its taker declared it cannot recover
// (ScopedLock(mutex, fail_if_torn)).
[[noreturn]] void torn_unrecoverable() noexcept {
    lock_defect("a Mutex was left held by a crashed ManagedThread and its taker cannot recover torn state");
}

bool marked_broken(u64& owner) noexcept {
    const u64 word = std::atomic_ref<u64>(owner).load(std::memory_order_acquire);
    const bool result = (word & managed::broken_mutex_mark) != 0;
    return result;
}

} // namespace

// The root of a crashed ManagedThread (managed_thread.cpp, break_locks):
// marks the Mutex broken and, on the thread that holds it, lets it go, so
// the next lock takes it and reports torn instead of waiting for ever.
void detail::break_plain_mutex(void* const address, const bool on_holder_thread) noexcept {
    Mutex& mutex = *static_cast<Mutex*>(address);
    std::atomic_ref<u64>(mutex.owner_).fetch_or(managed::broken_mutex_mark, std::memory_order_acq_rel);
    if (on_holder_thread) thread_backend::mutex_unlock(MutableView<unsigned char>(mutex.storage_).data());
}

namespace {

LockIntegrity note_taken(Mutex& mutex, u64& owner) noexcept {
    managed::plain_lock_taken(&mutex);
    const LockIntegrity result = marked_broken(owner) ? LockIntegrity::torn : LockIntegrity::whole;
    return result;
}

} // namespace

Mutex::Mutex() noexcept { thread_backend::mutex_create(MutableView<unsigned char>(storage_).data()); }

Mutex::~Mutex() {
#if defined(STXLIB_LOCK_CHECKS)
    if (owner_of(owner_) != 0) lock_defect("a Mutex was destroyed while held");
#endif
    thread_backend::mutex_destroy(MutableView<unsigned char>(storage_).data());
}

// On a ManagedThread the held span is critical (managed_runtime.hpp): the
// count follows the acquisition, and the release takes a preempt that
// waited for it.
STXLIB_UNTRACED void Mutex::lock() noexcept {
    static_cast<void>(acquire());
}

STXLIB_UNTRACED LockIntegrity Mutex::acquire() noexcept {
#if defined(STXLIB_LOCK_CHECKS)
    const u64 caller = check_not_held(owner_);
    managed::plain_lock_entering();
    thread_backend::mutex_lock(MutableView<unsigned char>(storage_).data());
    const LockIntegrity result = note_taken(*this, owner_);
    set_owner(owner_, caller);
#else
    managed::plain_lock_entering();
    thread_backend::mutex_lock(storage_);
    const LockIntegrity result = note_taken(*this, owner_);
#endif
    return result;
}

void Mutex::mark_whole() noexcept {
    std::atomic_ref<u64>(owner_).fetch_and(~managed::broken_mutex_mark, std::memory_order_acq_rel);
}

ScopedLock::ScopedLock(Mutex& mutex, FailIfTorn) noexcept : mutex_(mutex) {
    integrity_ = mutex_.acquire();
    if (integrity_ == LockIntegrity::torn) torn_unrecoverable();
}

STXLIB_UNTRACED bool Mutex::try_lock() noexcept {
#if defined(STXLIB_LOCK_CHECKS)
    // A try on a mutex the caller holds is the same defect (the host's
    // answer would be EBUSY on one host and EDEADLK or success on another).
    // A run whose lock record is full is refused the try (no lock it holds
    // goes unrecorded); a failed try counts nothing (the count follows the
    // acquisition).
    const u64 caller = check_not_held(owner_);
    if (!managed::plain_lock_try_entering()) return false;
    const bool result = thread_backend::mutex_try_lock(MutableView<unsigned char>(storage_).data());
    if (result) {
        static_cast<void>(note_taken(*this, owner_));
        set_owner(owner_, caller);
    }
#else
    if (!managed::plain_lock_try_entering()) return false;
    const bool result = thread_backend::mutex_try_lock(storage_);
    if (result) static_cast<void>(note_taken(*this, owner_));
#endif
    return result;
}

STXLIB_UNTRACED void Mutex::unlock() noexcept {
#if defined(STXLIB_LOCK_CHECKS)
    check_held(owner_);
    set_owner(owner_, 0);
#endif
    thread_backend::mutex_unlock(MutableView<unsigned char>(storage_).data());
    managed::plain_lock_released(this);
}

ConditionVariable::ConditionVariable() noexcept {
    thread_backend::condition_create(MutableView<unsigned char>(storage_).data());
}

ConditionVariable::~ConditionVariable() {
    thread_backend::condition_destroy(MutableView<unsigned char>(storage_).data());
}

namespace {

// One host wait, interval or not. The host releases the mutex for the wait,
// so in check builds the owner is cleared before and restored after. True
// when the host reports a timeout.
// On a ManagedThread a wait is cut into slices of managed_wait_slice: the
// run's Mutex stays counted as held while the host waits (its held span is
// critical), so a condemned run is taken between slices, after the mutex
// is let go (the caller's lock is in a frame the root skips).
constexpr Duration managed_wait_slice = Duration::milliseconds(10);

// Let go only when the run is then taken: with another lock or a foreign
// lock held it is not, and the wait goes on with its mutex held.
void leave_if_condemned(Mutex& held, unsigned char* const storage) noexcept {
    managed::Slot* const slot = managed::current_slot();
    if (slot == nullptr) return;
    if (!managed::condemned_now(*slot)) return;
    if (!managed::takeable_holding_one(*slot)) return;
    thread_backend::mutex_unlock(storage);
    managed::plain_lock_released(&held);
    managed::yield_if_condemned();
}

// A wait region (managed_runtime.hpp): the host's condition wait is never
// jumped out of; the run is taken between slices.
bool host_wait(Mutex& held, unsigned char (&condition_storage)[64], unsigned char (&mutex_storage)[64], u64& owner,
               bool timed, Duration interval) noexcept {
    const managed::SafeRegion region(managed::SafeRegion::Kind::wait);
    if (managed::current_slot() != nullptr && (!timed || managed_wait_slice < interval)) {
        timed = true;
        interval = managed_wait_slice;
    }
    unsigned char* const condition = MutableView<unsigned char>(condition_storage).data();
    unsigned char* const mutex = MutableView<unsigned char>(mutex_storage).data();
#if defined(STXLIB_LOCK_CHECKS)
    check_held(owner);
    const u64 caller = owner_of(owner);
    set_owner(owner, 0);
#else
    static_cast<void>(owner);
#endif
    bool host_timeout = false;
    const trace::WaitScope waiting{};
    if (timed) {
        host_timeout = thread_backend::condition_wait_for(condition, mutex, interval);
    } else {
        thread_backend::condition_wait(condition, mutex);
    }
#if defined(STXLIB_LOCK_CHECKS)
    set_owner(owner, caller);
#endif
    leave_if_condemned(held, mutex);
    return host_timeout;
}

} // namespace

void ConditionVariable::wait_held(Mutex& mutex, const WaitPredicate predicate, const void* const context) noexcept {
    require_predicate(predicate);
    while (!predicate(context)) {
        static_cast<void>(host_wait(mutex, storage_, mutex.storage_, mutex.owner_, false, Duration()));
    }
}

// The host wait takes a relative interval, measured here against
// IntervalTime, so the deadline means the same on every host whatever clock
// the host's wait uses; timed_out is decided by IntervalTime alone, after
// the predicate was found false.
WaitResult ConditionVariable::wait_held_until(Mutex& mutex, const WaitPredicate predicate, const void* const context,
                                              const IntervalTime deadline) noexcept {
    require_predicate(predicate);
    for (;;) {
        if (predicate(context)) return WaitResult::satisfied;
        const IntervalTime now = IntervalTime::now();
        if (!(now < deadline)) return WaitResult::timed_out;
        static_cast<void>(host_wait(mutex, storage_, mutex.storage_, mutex.owner_, true, deadline.since(now)));
    }
}

void ConditionVariable::wait(ScopedLock& lock, const WaitPredicate predicate, const void* const context) noexcept {
    wait_held(lock.mutex_, predicate, context);
}

WaitResult ConditionVariable::wait_until(ScopedLock& lock, const WaitPredicate predicate, const void* const context,
                                         const IntervalTime deadline) noexcept {
    const WaitResult result = wait_held_until(lock.mutex_, predicate, context, deadline);
    return result;
}

WaitResult ConditionVariable::wait_for(ScopedLock& lock, const WaitPredicate predicate, const void* const context,
                                       const Duration interval) noexcept {
    // IntervalTime::after saturates (clocks.hpp), as stx_auxlib's
    // deadline_after did.
    const WaitResult result = wait_held_until(lock.mutex_, predicate, context, IntervalTime::now().after(interval));
    return result;
}

namespace {

void require_held(const UniqueLock& lock) noexcept {
    STXLIB_REQUIRE(lock.owns(), "ConditionVariable: a wait needs a UniqueLock that holds its mutex");
}

} // namespace

void ConditionVariable::wait(UniqueLock& lock, const WaitPredicate predicate, const void* const context) noexcept {
    require_held(lock);
    wait_held(*lock.mutex_, predicate, context);
}

WaitResult ConditionVariable::wait_until(UniqueLock& lock, const WaitPredicate predicate, const void* const context,
                                         const IntervalTime deadline) noexcept {
    require_held(lock);
    const WaitResult result = wait_held_until(*lock.mutex_, predicate, context, deadline);
    return result;
}

WaitResult ConditionVariable::wait_for(UniqueLock& lock, const WaitPredicate predicate, const void* const context,
                                       const Duration interval) noexcept {
    require_held(lock);
    const WaitResult result = wait_held_until(*lock.mutex_, predicate, context, IntervalTime::now().after(interval));
    return result;
}

STXLIB_UNTRACED void ConditionVariable::notify_one() noexcept {
    thread_backend::condition_notify_one(MutableView<unsigned char>(storage_).data());
}

STXLIB_UNTRACED void ConditionVariable::notify_all() noexcept {
    thread_backend::condition_notify_all(MutableView<unsigned char>(storage_).data());
}

// ---- RecursiveMutex -----------------------------------------------------------

// holder_ is accessed atomically (relaxed): only the holder stores its own
// identity there, so a thread that reads its own identity is the holder,
// and any other value means "not me" whatever its age. depth_ is the
// holder's alone, ordered by mutex_.

namespace {

// holder_ is mutable, so the const query loads it here too.
u64 holder_of(u64& holder) noexcept {
    const u64 result = std::atomic_ref<u64>(holder).load(std::memory_order_relaxed);
    return result;
}

void set_holder(u64& holder, const u64 value) noexcept {
    std::atomic_ref<u64>(holder).store(value, std::memory_order_relaxed);
}

} // namespace

RecursiveMutex::~RecursiveMutex() {
    if (holder_of(holder_) != 0) lock_defect("a RecursiveMutex was destroyed while held");
}

STXLIB_UNTRACED void RecursiveMutex::lock() noexcept {
    const u64 caller = current_thread().value();
    if (holder_of(holder_) == caller) {
        if (depth_ == maximum_recursive_depth) lock_defect("a RecursiveMutex was locked past its greatest depth");
        depth_ = depth_ + 1;
        return;
    }
    mutex_.lock();
    set_holder(holder_, caller);
    depth_ = 1;
}

STXLIB_UNTRACED bool RecursiveMutex::try_lock() noexcept {
    const u64 caller = current_thread().value();
    if (holder_of(holder_) == caller) {
        if (depth_ == maximum_recursive_depth) lock_defect("a RecursiveMutex was locked past its greatest depth");
        depth_ = depth_ + 1;
        return true;
    }
    if (!mutex_.try_lock()) return false;
    set_holder(holder_, caller);
    depth_ = 1;
    return true;
}

STXLIB_UNTRACED void RecursiveMutex::unlock() noexcept {
    if (holder_of(holder_) != current_thread().value()) {
        lock_defect("a thread unlocked a RecursiveMutex it does not hold");
    }
    depth_ = depth_ - 1;
    if (depth_ != 0) return;
    set_holder(holder_, 0);
    mutex_.unlock();
}

bool RecursiveMutex::held_by_current_thread() const noexcept {
    const bool result = holder_of(holder_) == current_thread().value();
    return result;
}

// stxlib/detail/cancellation.hpp: the boundary's entry to the host's switch.
namespace detail {

i32 cancellation_off() noexcept {
    const i32 result = host::cancellation_off();
    return result;
}

void restore_cancellation(const i32 previous) noexcept { host::restore_cancellation(previous); }

} // namespace detail

// The first caller to take the mutex runs `entry`; later callers wait on the
// mutex and then see done_. (call_once's inline acquire load lets finished
// callers skip the mutex.)
void call_once_slow_t::operator()(OnceFlag& flag, void (*const entry)(void* context) noexcept, void* const context) const noexcept {
    const ScopedLock lock(flag.mutex_);
    if (__atomic_load_n(&flag.done_, __ATOMIC_RELAXED) != 0) return;
    entry(context);
    __atomic_store_n(&flag.done_, 1U, __ATOMIC_RELEASE);
}

// ---- Thread -------------------------------------------------------------------

// Who releases a Thread's state: the owner (after join), or, once the owner
// abandoned it, the thread itself when its entry returns. One atomic
// exchange by each side decides it.
namespace {
enum class StateHolder : u32 {
    owner = 0,          // the Thread holds it and the entry is running
    entry_returned = 1, // the entry returned while the Thread still held it
    abandoned = 2,      // the Thread gave it up while the entry was running
};
} // namespace

// Owned by the Thread; the host thread borrows it until joined, or owns it
// once abandoned. `joined` and `host` are the owner's alone; `holder` is
// exchanged once by each side (StateHolder).
struct Thread::State final {
    Entry entry{nullptr};
    void* context{nullptr};
    StopSignal stop{};
    ThreadIdentity identity{};
    u64 host{0};
    bool joined{false};
    std::atomic<u32> holder{static_cast<u32>(StateHolder::owner)};
};

namespace {

void release_state(Thread::State* const state) noexcept {
    (*state).~State();
    memory::release(state);
}

} // namespace

// The host thread's body (thread_backend.hpp): adopt the identity the owner
// issued, record the thread's stack bounds while nothing has failed yet
// (state.hpp, note_thread_stack), run the entry, end the thread's records
// (threads.hpp, "Thread records"), then hand the state back: released here
// when the owner abandoned the thread, else left to the owner's join.
// Nothing touches `started` after the exchange unless this side owns it.
void thread_backend::run_started_thread(void* const address) noexcept {
    Thread::State& started = *static_cast<Thread::State*>(address);
    state::current_flags().thread_identity = started.identity.value();
    state::note_current_stack();
    started.entry(started.stop, started.context);
    STXLIB_EARLY_EXIT_WHOLE("the entry has returned and no STXlib lock is held; the release callbacks are the "
                            "consumer's, and an early exit out of one leaves the thread's state to the owner");
    end_thread_records();
    const u32 previous =
        started.holder.exchange(static_cast<u32>(StateHolder::entry_returned), std::memory_order_acq_rel);
    if (previous == static_cast<u32>(StateHolder::abandoned)) release_state(&started);
}

namespace {

// Requests a stop and joins; a thread disposing of its own Thread cannot join
// itself, which is a defect.
void finish_thread(Thread& thread) noexcept {
    thread.request_stop();
    const JoinResult result = thread.join();
    if (result == JoinResult::self_join) {
        const ErrorRecord record =
            ErrorRecord::make(ErrorKind::internal_failure, "stxlib.threads.join",
                              ErrorDetail{.message = "a thread destroyed its own Thread, which cannot join itself"});
        fail_fast(record);
    }
}

} // namespace

Thread::~Thread() {
    if (state_ == nullptr) return;
    finish_thread(*this);
    // Let go before releasing (AGENTS.md, rule 1).
    State* const held = state_;
    state_ = nullptr;
    release_state(held);
}

Thread& Thread::operator=(Thread&& other) noexcept {
    if (this == &other) return *this;
    if (state_ != nullptr) finish_thread(*this);
    State* const held = state_;
    state_ = other.state_;
    other.state_ = nullptr;
    if (held != nullptr) release_state(held);
    return *this;
}

OperationResult<Thread> Thread::start(const Entry entry, void* const context, const usize stack_bytes) noexcept {
    const Operation operation = "stxlib.threads.start";
    if (!detail::ic::threads::admits_start_entry(entry)) {
        const ErrorRecord refused = ErrorRecord::make(
            ErrorKind::invalid_argument, operation,
            ErrorDetail{.code = static_cast<u32>(ThreadFailure::no_entry), .message = "a thread needs an entry"});
        return OperationResult<Thread>::failure(refused);
    }
    if (!detail::ic::threads::admits_start_stack(stack_bytes)) {
        const ErrorRecord refused =
            ErrorRecord::make(ErrorKind::invalid_argument, operation,
                              ErrorDetail{.code = static_cast<u32>(ThreadFailure::stack_size_out_of_range),
                                          .message = "a thread's stack size is outside STXlib's bounds"});
        return OperationResult<Thread>::failure(refused);
    }
    const u64 identity = issue_identity();
    if (identity == 0) {
        const ErrorRecord exhausted = ErrorRecord::make(
            ErrorKind::limit_exceeded, operation, ErrorDetail{.message = "every thread identity has been issued"});
        return OperationResult<Thread>::failure(exhausted);
    }
    void* const block = memory::allocate(sizeof(State), alignof(State));
    if (block == nullptr) return OperationResult<Thread>::failure(ErrorRecord::make(ErrorKind::out_of_memory,
                                                                                    operation));
    State* const created = ::new (block) State();
    (*created).entry = entry;
    (*created).context = context;
    (*created).identity = ThreadIdentity::from_value(identity);
    ForeignCode host_failure{};
    if (!thread_backend::thread_start(created, stack_bytes, (*created).host, host_failure)) {
        release_state(created);
        const ErrorRecord refused =
            ErrorRecord::make(ErrorKind::limit_exceeded, operation,
                              ErrorDetail{.foreign = host_failure, .message = "the host refused another thread"});
        return OperationResult<Thread>::failure(refused);
    }
    OperationResult<Thread> result = OperationResult<Thread>::success(Thread(created));
    return result;
}

ThreadIdentity Thread::identity() const noexcept {
    if (state_ == nullptr || (*state_).joined) return ThreadIdentity();
    const ThreadIdentity result = (*state_).identity;
    return result;
}

void Thread::request_stop() noexcept {
    if (state_ == nullptr) return;
    (*state_).stop.request();
}

JoinResult Thread::join() noexcept {
    if (state_ == nullptr || (*state_).joined) return JoinResult::not_joinable;
    State& started = *state_;
    if (current_thread() == started.identity) return JoinResult::self_join;
    const trace::WaitScope waiting{};
    thread_backend::thread_join(started.host);
    started.joined = true;
    return JoinResult::joined;
}

// The owner lets go of the state first (AGENTS.md, rule 1), then exchanges
// the holder with the thread's end. The host handle is read before the
// exchange: once it is published as abandoned, the thread may release the
// state at any moment.
AbandonResult Thread::abandon() noexcept {
    if (state_ == nullptr || (*state_).joined) return AbandonResult::not_joinable;
    State* const held = state_;
    state_ = nullptr;
    State& started = *held;
    const u64 host = started.host;
    const u32 previous = started.holder.exchange(static_cast<u32>(StateHolder::abandoned), std::memory_order_acq_rel);
    if (previous == static_cast<u32>(StateHolder::entry_returned)) {
        // Only the body's last steps are left: join, then release here. A
        // thread abandoning itself cannot reach this branch, since its own
        // entry has not returned.
        const trace::WaitScope waiting{};
        thread_backend::thread_join(host);
        release_state(held);
        return AbandonResult::already_finished;
    }
    thread_backend::thread_detach(host);
    return AbandonResult::abandoned;
}

} // namespace stxlib
