// Contexts, channel cores, select and task groups (include/stxlib/channels.hpp).
//
// Waits. A channel wait with a context registered the channel's wake with
// it (ContextWaiter) before it took the lock, and its predicate reads the
// context: the wake notifies under the channel's mutex, so an end that
// comes between the predicate's look and the sleep is not missed. The
// context's deadline, when the chain has one, is the wait's timeout;
// without one the wait has none (the header's "Waiting for a context").
// Every wait re-checks its condition under the lock before sleeping
// (threads.hpp's predicate rule), so a send or close between the check and
// the sleep is never missed.

#include "stxlib/channels.hpp"

namespace stxlib {

namespace {

constexpr i64 no_deadline = i64_max;

bool context_ended(const Context* const context) noexcept {
    if (context == nullptr) return false;
    const bool result = (*context).done();
    return result;
}

// Waits on `condition` until `predicate` holds, or until the context's
// deadline when its chain has one (the caller's policy, not a look).
void wait_bounded(ConditionVariable& condition, ScopedLock& lock, const WaitPredicate predicate,
                  const void* const state, const Context* const context) noexcept {
    const IntervalTime deadline =
        context != nullptr ? (*context).deadline() : IntervalTime::from_nanoseconds(no_deadline);
    if (deadline.count_nanoseconds() == no_deadline) {
        // stxc-wait: peer a send, a receive, a close or the context's wake ends it
        condition.wait(lock, predicate, state);
    } else {
        // stxc-wait: peer bounded by the context's deadline; a send, a receive, a close or its wake ends it sooner
        static_cast<void>(condition.wait_until(lock, predicate, state, deadline));
    }
}

} // namespace

// ---- Context -------------------------------------------------------------------

Context::Context(const IntervalTime deadline) noexcept : deadline_(deadline) {}

Context::Context(const Context& parent, const IntervalTime deadline) noexcept
    : parent_(&parent), deadline_(deadline), depth_(parent.depth_ + 1) {
    STXLIB_REQUIRE(parent.depth_ + 1 < context_depth_limit, "Context: the chain of parents is too deep");
    __atomic_add_fetch(&parent.children_, 1u, __ATOMIC_ACQ_REL);
}

Context::Context(const ChildTag, const Context& parent) noexcept
    : parent_(&parent), deadline_(IntervalTime::from_nanoseconds(i64_max)), depth_(parent.depth_ + 1) {
    STXLIB_REQUIRE(parent.depth_ + 1 < context_depth_limit, "Context: the chain of parents is too deep");
    __atomic_add_fetch(&parent.children_, 1u, __ATOMIC_ACQ_REL);
}

Context::~Context() {
    STXLIB_REQUIRE(__atomic_load_n(&children_, __ATOMIC_ACQUIRE) == 0u,
                   "Context: destroyed while a child context borrows it");
    if (parent_ != nullptr) __atomic_sub_fetch(&(*parent_).children_, 1u, __ATOMIC_ACQ_REL);
    const ScopedLock lock(waiters_mutex_);
    STXLIB_REQUIRE(waiters_ == nullptr, "Context: destroyed while a waiter is registered with it");
}

void Context::cancel(const ContextEnd reason) noexcept {
    STXLIB_REQUIRE(reason != ContextEnd::live, "Context::cancel: a context cannot be cancelled into live");
    u8 expected = static_cast<u8>(ContextEnd::live);
    // The first end is kept: the exchange succeeds only from live. It is
    // stored before the waiter lock is taken, and a waiter registers under
    // that lock before it checks: either this walk finds the waiter, or the
    // waiter's check, ordered after this store by the lock, sees the end
    // (proofs/genmc/stxlib_context_wake.c).
    const bool ended = __atomic_compare_exchange_n(&reason_, &expected, static_cast<u8>(reason), false,
                                                   __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    if (!ended) return;
    const ScopedLock lock(waiters_mutex_);
    for (const detail::ContextWaitLink* link = waiters_; link != nullptr; link = (*link).next) {
        const ContextWake& wake = *(*link).wake;
        wake.wake(wake.target);
    }
}

ContextEnd Context::end() const noexcept {
    // Own and ancestors' explicit ends first, nearest first; then the
    // deadlines. The chain is at most context_depth_limit long (checked at
    // construction), so the walk is bounded.
    const Context* link = this;
    for (u32 step = 0; step < context_depth_limit && link != nullptr; ++step) {
        const u8 reason = __atomic_load_n(&(*link).reason_, __ATOMIC_ACQUIRE);
        if (reason != static_cast<u8>(ContextEnd::live)) return static_cast<ContextEnd>(reason);
        link = (*link).parent_;
    }
    const IntervalTime earliest = deadline();
    if (earliest.count_nanoseconds() != i64_max && !(IntervalTime::now() < earliest)) {
        return ContextEnd::deadline_passed;
    }
    return ContextEnd::live;
}

IntervalTime Context::deadline() const noexcept {
    IntervalTime earliest = deadline_;
    const Context* link = parent_;
    for (u32 step = 0; step < context_depth_limit && link != nullptr; ++step) {
        if ((*link).deadline_ < earliest) earliest = (*link).deadline_;
        link = (*link).parent_;
    }
    return earliest;
}

// ---- ContextWaiter -------------------------------------------------------------

ContextWaiter::ContextWaiter(const Context* const context, const ContextWake wake) noexcept : wake_(wake) {
    if (context == nullptr) return;
    STXLIB_REQUIRE(wake.wake != nullptr, "ContextWaiter: a wake without a function");
    const Context* link = context;
    for (u32 step = 0; step < context_depth_limit && link != nullptr; ++step) {
        detail::ContextWaitLink& node = links_[count_];
        node.wake = &wake_;
        {
            const ScopedLock lock((*link).waiters_mutex_);
            node.previous = nullptr;
            node.next = (*link).waiters_;
            if (node.next != nullptr) (*node.next).previous = &node;
            (*link).waiters_ = &node;
        }
        contexts_[count_] = link;
        count_ = count_ + 1;
        link = (*link).parent_;
    }
}

ContextWaiter::~ContextWaiter() {
    for (u32 index = 0; index < count_; ++index) {
        const Context& context = *contexts_[index];
        detail::ContextWaitLink& node = links_[index];
        const ScopedLock lock(context.waiters_mutex_);
        if (node.previous != nullptr) {
            (*node.previous).next = node.next;
        } else {
            context.waiters_ = node.next;
        }
        if (node.next != nullptr) (*node.next).previous = node.previous;
    }
}

// ---- ChannelNotifier -------------------------------------------------------------

namespace {

struct NotifierWait final {
    const u64* signals;
    u64 seen;
};

bool notifier_signalled(const void* const context) noexcept {
    const NotifierWait& wait = *static_cast<const NotifierWait*>(context);
    const bool result = *wait.signals != wait.seen;
    return result;
}

} // namespace

void ChannelNotifier::signal() noexcept {
    {
        ScopedLock lock(mutex_);
        signals_ = signals_ + 1; // wraps after 2^64 signals: only inequality is read
    }
    signalled_.notify_all();
}

u64 ChannelNotifier::signals() noexcept {
    ScopedLock lock(mutex_);
    const u64 result = signals_;
    return result;
}

void ChannelNotifier::wait(const u64 seen, const IntervalTime until) noexcept {
    ScopedLock lock(mutex_);
    const NotifierWait wait_state{&signals_, seen};
    if (until.count_nanoseconds() == no_deadline) {
        // stxc-wait: peer a watched channel's send or close, or the context's wake, signals it
        signalled_.wait(lock, &notifier_signalled, &wait_state);
    } else {
        // stxc-wait: peer bounded by the select's deadline; a signal ends it sooner
        static_cast<void>(signalled_.wait_until(lock, &notifier_signalled, &wait_state, until));
    }
}

void ChannelNotifier::signal_wake(void* const notifier) noexcept { (*static_cast<ChannelNotifier*>(notifier)).signal(); }

// ---- ChannelCore -------------------------------------------------------------------

namespace {

struct RoomWait final {
    const usize* count;
    usize capacity;
    const bool* closed;
    const Context* context;
};

bool room_or_closed(const void* const state) noexcept {
    const RoomWait& wait = *static_cast<const RoomWait*>(state);
    const bool result = *wait.closed || *wait.count < wait.capacity || context_ended(wait.context);
    return result;
}

struct RecordWait final {
    const usize* count;
    const bool* closed;
    const Context* context;
};

bool record_or_closed(const void* const state) noexcept {
    const RecordWait& wait = *static_cast<const RecordWait*>(state);
    const bool result = *wait.closed || *wait.count != 0 || context_ended(wait.context);
    return result;
}

} // namespace

usize ChannelCore::write_slot() const noexcept {
    // head_ < capacity_ and count_ < capacity_ (a send waits for room), so
    // the sum is below twice the capacity and the subtraction wraps once.
    const usize position = head_ + count_;
    const usize result = position < capacity_ ? position : position - capacity_;
    return result;
}

void ChannelCore::note_sent() noexcept { count_ = count_ + 1; }

void ChannelCore::note_received() noexcept {
    head_ = head_ + 1 == capacity_ ? 0 : head_ + 1;
    count_ = count_ - 1;
}

ChannelStatus ChannelCore::wait_for_room(ScopedLock& lock, const Context* const context) noexcept {
    const RoomWait wait{&count_, capacity_, &closed_, context};
    for (;;) {
        if (closed_) return ChannelStatus::closed;
        if (count_ < capacity_) return ChannelStatus::delivered;
        if (context_ended(context)) return ChannelStatus::ended;
        wait_bounded(not_full_, lock, &room_or_closed, &wait, context);
    }
}

ChannelStatus ChannelCore::wait_for_record(ScopedLock& lock, const Context* const context) noexcept {
    const RecordWait wait{&count_, &closed_, context};
    for (;;) {
        if (count_ != 0) return ChannelStatus::delivered;
        if (closed_) return ChannelStatus::closed;
        if (context_ended(context)) return ChannelStatus::ended;
        wait_bounded(not_empty_, lock, &record_or_closed, &wait, context);
    }
}

void ChannelCore::wake_for_context(void* const channel) noexcept {
    ChannelCore& core = *static_cast<ChannelCore*>(channel);
    {
        // Taken and released before the notification: a waiter that read the
        // context under the lock is asleep by now (the header's "Waiting for
        // a context").
        const ScopedLock lock(core.mutex_);
    }
    core.not_empty_.notify_all();
    core.not_full_.notify_all();
}

void ChannelCore::wake_receivers() noexcept {
    not_empty_.notify_one();
    // The notifiers are signalled under this channel's lock: a select
    // detaches its notifier (taking this lock) before the notifier ends, so
    // a notifier read here is alive until the lock is released.
    // ChannelNotifier::signal takes only the notifier's own lock, and no
    // code takes a channel's lock under a notifier's, so the one nesting is
    // channel, then notifier. (The header's "never" refers to channel
    // locks: no channel lock is taken under another's.)
    ScopedLock lock(mutex_);
    for (usize slot = 0; slot < notifier_capacity; ++slot) {
        if (notifiers_[slot] != nullptr) (*notifiers_[slot]).signal();
    }
}

void ChannelCore::wake_senders() noexcept { not_full_.notify_one(); }

void ChannelCore::close() noexcept {
    {
        ScopedLock lock(mutex_);
        if (closed_) return;
        closed_ = true;
        for (usize slot = 0; slot < notifier_capacity; ++slot) {
            if (notifiers_[slot] != nullptr) (*notifiers_[slot]).signal();
        }
    }
    not_empty_.notify_all();
    not_full_.notify_all();
}

bool ChannelCore::is_closed() noexcept {
    ScopedLock lock(mutex_);
    const bool result = closed_;
    return result;
}

usize ChannelCore::count() noexcept {
    ScopedLock lock(mutex_);
    const usize result = count_;
    return result;
}

bool ChannelCore::receivable() noexcept {
    ScopedLock lock(mutex_);
    const bool result = count_ != 0 || closed_;
    return result;
}

bool ChannelCore::attach(ChannelNotifier& notifier) noexcept {
    ScopedLock lock(mutex_);
    for (usize slot = 0; slot < notifier_capacity; ++slot) {
        if (notifiers_[slot] == nullptr) {
            notifiers_[slot] = &notifier;
            return true;
        }
    }
    return false;
}

void ChannelCore::detach(ChannelNotifier& notifier) noexcept {
    ScopedLock lock(mutex_);
    for (usize slot = 0; slot < notifier_capacity; ++slot) {
        if (notifiers_[slot] == &notifier) notifiers_[slot] = nullptr;
    }
}

// ---- select --------------------------------------------------------------------

namespace {

// Detaches a select's notifier from the channels it was attached to, on
// every exit (house style, section 2: state set for an operation belongs to
// a scope object).
class SelectAttachment final {
public:
    SelectAttachment(const View<ChannelCore*> channels, ChannelNotifier& notifier) noexcept
        : channels_(channels), notifier_(notifier) {}
    ~SelectAttachment() {
        for (usize index = 0; index < attached_; ++index) (*channels_[index]).detach(notifier_);
    }
    SelectAttachment(const SelectAttachment&) = delete;
    SelectAttachment& operator=(const SelectAttachment&) = delete;

    // Attaches to every channel, in order; false when one refuses (the
    // ones attached so far are detached by the destructor).
    [[nodiscard]] bool attach_all() noexcept {
        for (usize index = 0; index < channels_.count(); ++index) {
            if (!(*channels_[index]).attach(notifier_)) return false;
            attached_ = index + 1;
        }
        return true;
    }

private:
    View<ChannelCore*> channels_;
    ChannelNotifier& notifier_;
    usize attached_{0};
};

} // namespace

SelectResult select_receivable_t::operator()(const View<ChannelCore*> channels, const Context& context) const noexcept {
    STXLIB_REQUIRE(!channels.empty(), "select_receivable: no channels");
    for (usize index = 0; index < channels.count(); ++index) {
        STXLIB_REQUIRE(channels[index] != nullptr, "select_receivable: a null channel");
    }
    ChannelNotifier notifier;
    SelectAttachment attachment(channels, notifier);
    if (!attachment.attach_all()) return SelectResult::too_many_selects();
    // Before the first look: an end after it signals the notifier.
    const ContextWaiter waiter(&context, ContextWake{&notifier, &ChannelNotifier::signal_wake});
    for (;;) {
        // Read the signal count before looking, so a send after the look
        // is a signal the wait sees.
        const u64 seen = notifier.signals();
        for (usize index = 0; index < channels.count(); ++index) {
            if ((*channels[index]).receivable()) return SelectResult::ready(index);
        }
        if (context.done()) return SelectResult::ended();
        notifier.wait(seen, context.deadline());
    }
}

// ---- TaskGroup --------------------------------------------------------------------

TaskGroup::~TaskGroup() {
    request_stop();
    join();
}

OperationStatus TaskGroup::start(const Thread::Entry entry, void* const context, const usize stack_bytes) noexcept {
    if (count_ == task_group_capacity) {
        const ErrorRecord full = ErrorRecord::make(ErrorKind::limit_exceeded, "stxlib.tasks.start");
        return OperationStatus::failure(full);
    }
    OperationResult<Thread> started = Thread::start(entry, context, stack_bytes);
    if (started.failed()) return started.status();
    threads_[count_] = static_cast<OperationResult<Thread>&&>(started).take_value();
    count_ = count_ + 1;
    return OperationStatus::success();
}

void TaskGroup::request_stop() noexcept {
    for (usize index = 0; index < count_; ++index) threads_[index].request_stop();
}

void TaskGroup::join() noexcept {
    for (usize index = 0; index < count_; ++index) static_cast<void>(threads_[index].join());
    for (usize index = 0; index < count_; ++index) threads_[index] = Thread();
    count_ = 0;
}

} // namespace stxlib
