// The exception runtime's core (runtime.hpp), the same on every platform.
//
// A throw searches first and unwinds afterwards. The search reads our own
// frames' tables and touches nothing, so when it finds no handler, or meets
// a frame that is not ours, the program stops with its whole stack in place.
// An exception never crosses a frame that is not ours.
//
// Threads. A Shared block may be held and thrown by several threads at once;
// its count and its first Flight's claim are atomic. A Flight belongs to one
// thread. Everything else is the thread's own record (host_*.cpp).

#include "hosted/exceptions/reserve.hpp"
#include "hosted/exceptions/runtime.hpp"

#if defined(STXLIB_OWN_EXCEPTIONS)

#include "stxlib/detail/early_exit.hpp"

#include <new>

namespace stxlib::exceptions {

namespace {

constexpr usize head_bytes = sizeof(Shared) + sizeof(Flight);
// A pointer object caught by reference is read from behind the Flight.
constexpr usize extra_flight_bytes = sizeof(Flight) + 16;

static_assert(std::atomic<i64>::is_always_lock_free && std::atomic<u32>::is_always_lock_free);

constinit Reserve reserve{};

// --- the report -----------------------------------------------------------------------

// Fixed text, written in one call so that two threads' reports do not mix.
class Report final {
public:
    void text(const char* from) noexcept {
        while (*from != '\0' && count_ < capacity) {
            text_[count_] = *from;
            count_ += 1;
            from += 1;
        }
    }
    void hexadecimal(const uptr value) noexcept {
        text("0x");
        u32 shift = 60;
        while (shift != 0 && (value >> shift) == 0) shift -= 4;
        while (count_ < capacity) {
            text_[count_] = "0123456789abcdef"[(value >> shift) & 15];
            count_ += 1;
            if (shift == 0) break;
            shift -= 4;
        }
    }
    void write() const noexcept { write_error(text_, count_); }

private:
    static constexpr usize capacity = 4096;
    char text_[capacity];
    usize count_{0};
};

void write_report(const char* const why, const Flight* const flight) noexcept {
    Report report;
    report.text("stxlib: exception: ");
    report.text(why);
    report.text("\n");
    if (flight != nullptr && (*flight).shared == nullptr) report.text("stxlib: exception: thrown by another runtime\n");
    if (flight != nullptr && (*flight).shared != nullptr) {
        const Shared& shared = *(*flight).shared;
        report.text("stxlib: exception: type ");
        report.text(type_name(shared.type));
        report.text(", thrown at (address, offset in its image):\n");
        const u32 count = shared.trace_count.load(std::memory_order_acquire);
        for (u32 index = 0; index < count; ++index) {
            Module module{};
            const uptr address = shared.trace[index];
            report.text("  ");
            report.hexadecimal(address);
            if (find_module(address - 1, module)) {
                report.text(" ");
                report.hexadecimal(address - module.base);
            }
            report.text("\n");
        }
    }
    report.write();
}

// --- blocks -----------------------------------------------------------------------------

[[nodiscard]] void* take_block(const usize bytes, u32& slot) noexcept {
#if defined(_WIN32)
    void* const block = process_runtime().take(bytes, slot);
#else
    void* const block = take_own_block(bytes, slot);
#endif
    return block;
}

void drop_block(void* const block, const u32 slot) noexcept {
#if defined(_WIN32)
    process_runtime().drop(block, slot);
#else
    drop_own_block(block, slot);
#endif
}

// Another runtime caught our exception as a foreign one and has finished
// with it, or drops it: it left its flight without __cxa_begin_catch.
void release_from_outside(const int reason, Header* const header) {
    static_cast<void>(reason);
    ThreadExceptions thread = thread_exceptions();
    thread.uncaught -= 1;
    thread.landing = nullptr;
    Flight& flight = flight_of(header);
    flight.handlers = 1;
    flight.below = thread.handled;
    thread.handled = &flight;
    set_thread_exceptions(thread);
    end_catch();
}

void prepare(Flight& flight, Shared& shared) noexcept {
    flight.shared = &shared;
    flight.below = nullptr;
    flight.received = nullptr;
    flight.handlers = 0;
    flight.header.owner = our_exception;
    flight.header.release = &release_from_outside;
    flight.header.unused[0] = 0;
    flight.header.unused[1] = 0;
}

[[nodiscard]] Flight& first_flight(const Shared& shared) noexcept {
    Flight& result = *reinterpret_cast<Flight*>(static_cast<Byte*>(shared.object) - sizeof(Flight));
    return result;
}

void drop_flight(Flight& flight) noexcept {
    Shared* const shared = flight.shared;
    if (flight.first != 0) {
        (*shared).first_flight_busy.store(0, std::memory_order_release);
    } else {
        drop_block(&flight, flight.reserve_slot);
    }
    release(shared);
}

// --- the two walks -------------------------------------------------------------------------

[[noreturn]] void land(Flight& flight, const Frame& frame, Context& context, const uptr landing,
                       const i64 selector) noexcept {
    const uptr stack = landing_stack(frame, context);
    if (stack == 0) stop("one of our unwind entries could not be read", &flight);
#if defined(__aarch64__) || defined(_M_ARM64)
    context.x[0] = reinterpret_cast<u64>(&flight.header);
    context.x[1] = static_cast<u64>(selector);
    context.stack = stack;
#else
    context.general[0] = reinterpret_cast<u64>(&flight.header); // rax
    context.general[2] = static_cast<u64>(selector);            // rdx
    context.general[stack_register] = stack;
#endif
    context.address = landing;
    stxlib_exception_restore(&context);
}

// From `context`, runs each frame's cleanups up to the handler the search
// chose. Each landing pad comes back here through _Unwind_Resume.
[[noreturn]] void run_cleanups(Flight& flight, Context& context) noexcept {
    Module module{};
    while (true) {
        Frame frame{};
        if (find_owner(module, context, frame) != FrameOwner::ours) {
            stop("a frame changed while an exception was unwinding", &flight);
        }
        if (frame.start == flight.handler_function && landing_stack(frame, context) == flight.handler_stack) {
            ThreadExceptions thread = thread_exceptions();
            thread.landing = &flight;
            set_thread_exceptions(thread);
            land(flight, frame, context, flight.landing, flight.selector);
        }
        const Catch found = look_up(module, frame, context.address, flight.shared);
        if (found.kind == CatchKind::cleanup) land(flight, frame, context, found.landing, 0);
        if (!step_out(module, frame, context)) stop("a frame of ours could not be unwound", &flight);
    }
}

// Keeps the walk's addresses in the block, once, and shows them to others.
class TraceRecorder final {
public:
    // Only the holder of the first Flight records, so no two threads write.
    explicit TraceRecorder(const Flight& flight) noexcept
        : shared_(*flight.shared),
          active_(flight.first != 0 && shared_.trace_count.load(std::memory_order_relaxed) == 0) {}

    void add(const uptr address) noexcept {
        if (!active_ || count_ == trace_capacity) return;
        shared_.trace[count_] = address;
        count_ += 1;
        shared_.trace_count.store(count_, std::memory_order_release);
    }
    [[nodiscard]] bool wants_more() const noexcept { return active_ && count_ < trace_capacity; }

private:
    Shared& shared_;
    bool active_;
    u32 count_{0};
};

} // namespace

void* take_own_block(const usize bytes, u32& slot) noexcept {
    slot = 0;
    void* const block = allocate_storage(bytes);
    if (block != nullptr) return block;
    void* const kept = reserve.take(bytes, slot);
    return kept;
}

void drop_own_block(void* const block, const u32 slot) noexcept {
    if (slot == 0) {
        release_storage(block);
    } else {
        reserve.give_back(slot);
    }
}

FrameOwner find_owner(Module& module, const Context& context, Frame& frame) noexcept {
    if (context.address == 0) return FrameOwner::foreign;
    const uptr inside = context.address - 1;
    if (inside < module.low || inside >= module.high) {
        module = Module{};
        if (!find_module(inside, module)) return FrameOwner::foreign;
    }
    if (!module.ours) return FrameOwner::foreign;
    return find_frame(module, inside, frame) ? FrameOwner::ours : FrameOwner::unreadable;
}

Flight& flight_of(Header* const header) noexcept {
    Flight& result = *reinterpret_cast<Flight*>(reinterpret_cast<Byte*>(header) - offsetof(Flight, header));
    return result;
}

Shared& shared_of(void* const object) noexcept {
    Shared& result = *reinterpret_cast<Shared*>(static_cast<Byte*>(object) - head_bytes);
    return result;
}

void raise(Flight& flight, Context& thrower) noexcept {
    ThreadExceptions thread = thread_exceptions();
    thread.uncaught += 1;
    set_thread_exceptions(thread);
    flight.header.unused[0] = 0;
    flight.header.unused[1] = 0;
    Context walk = thrower;
    Module module{};
    TraceRecorder trace{flight};
    bool found = false;
    // Past the handler the walk only completes the trace; what it cannot
    // read there is no defect of this throw.
    while (!found || trace.wants_more()) {
        Frame frame{};
        const FrameOwner owner = find_owner(module, walk, frame);
        if (owner != FrameOwner::ours) {
            if (found) break;
            if (owner == FrameOwner::unreadable) stop("one of our functions has no unwind entry", &flight);
            stop("nothing in our code catches this", &flight);
        }
        trace.add(walk.address);
        if (!found) {
            const Catch what = look_up(module, frame, walk.address, flight.shared);
            if (what.kind == CatchKind::forbidden) stop("it would leave a function declared noexcept", &flight);
            if (what.kind == CatchKind::unreadable) stop("one of our catch tables could not be read", &flight);
            if (what.kind == CatchKind::handler) {
                flight.handler_stack = landing_stack(frame, walk);
                if (flight.handler_stack == 0) stop("one of our unwind entries could not be read", &flight);
                flight.handler_function = frame.start;
                flight.landing = what.landing;
                flight.selector = what.selector;
                flight.received = what.received;
                found = true;
            }
        }
        if (!step_out(module, frame, walk)) {
            if (found) break;
            stop("one of our unwind entries could not be read", &flight);
        }
    }
    run_cleanups(flight, thrower);
}

void resume(Flight& flight, Context& context) noexcept {
    run_cleanups(flight, context);
}

void rethrow_handled(Context& context) noexcept {
    const ThreadExceptions thread = thread_exceptions();
    Flight* const top = thread.handled;
    if (top == nullptr) stop("a bare throw with no exception being handled", nullptr);
    if ((*top).handlers > 0) (*top).handlers = -(*top).handlers;
    if ((*top).shared == nullptr) rethrow_foreign(static_cast<Header*>((*top).received));
    raise(*top, context);
}

void rethrow_captured(Shared* const shared, Context& context) noexcept {
    if (shared == nullptr) stop("an empty exception_ptr was rethrown", nullptr);
    retain(shared);
    Flight* flight = &first_flight(*shared);
    u32 idle = 0;
    if ((*shared).first_flight_busy.compare_exchange_strong(idle, 1, std::memory_order_acquire, std::memory_order_relaxed)) {
        prepare(*flight, *shared);
        raise(*flight, context);
    }
    // In flight elsewhere, or handled further out on this very thread.
    u32 slot = 0;
    void* const block = take_block(extra_flight_bytes, slot);
    if (block == nullptr) stop("no memory left to rethrow a captured exception", nullptr);
    __builtin_memset(block, 0, extra_flight_bytes);
    flight = new (block) Flight{};
    prepare(*flight, *shared);
    (*flight).reserve_slot = static_cast<u16>(slot);
    const usize copied = (*shared).object_bytes < sizeof(void*) ? (*shared).object_bytes : sizeof(void*);
    __builtin_memcpy(flight + 1, (*shared).object, copied);
    raise(*flight, context);
}

// --- objects --------------------------------------------------------------------------------

void* allocate_object(const usize bytes) noexcept {
    u32 slot = 0;
    // A size no block can have is refused by the allocator like any other.
    const usize total = bytes > ~static_cast<usize>(0) - head_bytes ? bytes : head_bytes + bytes;
    void* const block = take_block(total, slot);
    if (block == nullptr) stop("no memory left to throw one", nullptr);
    Shared& shared = *new (block) Shared{};
    shared.references.store(1, std::memory_order_relaxed);
    shared.object = static_cast<Byte*>(block) + head_bytes;
    shared.object_bytes = bytes;
    shared.reserve_slot = slot;
    shared.first_flight_busy.store(1, std::memory_order_relaxed);
    Flight& flight = *new (static_cast<Byte*>(block) + sizeof(Shared)) Flight{};
    prepare(flight, shared);
    flight.first = 1;
    return shared.object;
}

void free_object(void* const object) noexcept {
    Shared& shared = shared_of(object);
    drop_block(&shared, shared.reserve_slot);
}

void retain(Shared* const shared) noexcept {
    if (shared != nullptr) (*shared).references.fetch_add(1, std::memory_order_relaxed);
}

void release(Shared* const shared) noexcept {
    if (shared == nullptr || (*shared).references.fetch_sub(1, std::memory_order_acq_rel) != 1) return;
    if ((*shared).destroy != nullptr) call_guarded((*shared).destroy, (*shared).object);
    drop_block(shared, (*shared).reserve_slot);
}

Shared* capture_current() noexcept {
    const ThreadExceptions thread = thread_exceptions();
    if (thread.handled == nullptr) return nullptr;
    Shared* const shared = (*thread.handled).shared;
    retain(shared);
    return shared;
}

// --- handlers ---------------------------------------------------------------------------------

void* begin_catch(Header* const header) noexcept {
    ThreadExceptions thread = thread_exceptions();
    if (is_ours(*header)) {
        Flight& flight = flight_of(header);
        // Negative: caught again before its rethrowing handler has ended.
        flight.handlers = flight.handlers < 0 ? -flight.handlers + 1 : flight.handlers + 1;
        if (thread.handled != &flight) {
            flight.below = thread.handled;
            thread.handled = &flight;
        }
        thread.uncaught -= 1;
        thread.landing = nullptr;
        set_thread_exceptions(thread);
        return flight.received;
    }
    // Another runtime's: a Flight with no Shared stands for it here.
    Flight* const top = thread.handled;
    if (top != nullptr && (*top).shared == nullptr && (*top).received == header) {
        (*top).handlers = (*top).handlers < 0 ? -(*top).handlers + 1 : (*top).handlers + 1;
        return header + 1;
    }
    u32 slot = 0;
    void* const block = take_block(sizeof(Flight), slot);
    if (block == nullptr) stop("no memory left to catch another runtime's exception", nullptr);
    Flight& flight = *new (block) Flight{};
    flight.received = header;
    flight.reserve_slot = static_cast<u16>(slot);
    flight.handlers = 1;
    flight.below = top;
    thread.handled = &flight;
    set_thread_exceptions(thread);
    return header + 1;
}

void end_catch() noexcept {
    ThreadExceptions thread = thread_exceptions();
    Flight* const flight = thread.handled;
    if (flight == nullptr) return;
    const bool rethrown = (*flight).handlers < 0;
    (*flight).handlers += rethrown ? 1 : -1;
    if ((*flight).handlers != 0) return;
    thread.handled = (*flight).below;
    set_thread_exceptions(thread);
    if ((*flight).shared != nullptr) {
        if (!rethrown) drop_flight(*flight); // else it is in flight again
        return;
    }
    Header* const header = static_cast<Header*>((*flight).received);
    drop_block(flight, (*flight).reserve_slot);
    if (!rethrown && (*header).release != nullptr) {
        STXLIB_EARLY_EXIT_WHOLE("the thread's record no longer names this exception");
        (*header).release(1, header); // 1: caught by another runtime (_URC_FOREIGN_EXCEPTION_CAUGHT)
    }
}

// --- the end -------------------------------------------------------------------------------------

void stop(const char* const why, Flight* const flight) noexcept {
    ThreadExceptions thread = thread_exceptions();
    write_report(why, flight);
    if (thread.stopping != 0) end_process(); // the terminate handler itself threw
    thread.stopping = 1;
    if (flight != nullptr && thread.handled != flight) {
        // For the terminate handler this is the current exception ([except.handle]).
        (*flight).below = thread.handled;
        (*flight).handlers = 1;
        thread.handled = flight;
    }
    set_thread_exceptions(thread);
    run_terminate_handler();
}

void terminate_program() noexcept {
    const ThreadExceptions thread = thread_exceptions();
    if (thread.landing != nullptr) stop("it left a function declared noexcept", thread.landing);
    stop("std::terminate was called", thread.handled);
}

} // namespace stxlib::exceptions

extern "C" {

void stxlib_exception_rethrow_from(void* const, void* const, void* const,
                                   stxlib::exceptions::Context* const context) noexcept {
    stxlib::exceptions::rethrow_handled(*context);
}

void stxlib_exception_resume_from(void* const exception, void* const, void* const,
                                  stxlib::exceptions::Context* const context) noexcept {
    using namespace stxlib::exceptions;
    Header* const header = static_cast<Header*>(exception);
    // unused[1] is set while another unwinder carries our exception (it
    // keeps the handler's frame there): that unwinder goes on with it.
    if (!is_ours(*header) || (*header).unused[1] != 0) resume_foreign(header);
    resume(flight_of(header), *context);
}

void stxlib_exception_rethrow_captured_from(void* const captured, void* const, void* const,
                                            stxlib::exceptions::Context* const context) noexcept {
    stxlib::exceptions::rethrow_captured(static_cast<stxlib::exceptions::Shared*>(captured), *context);
}

const char* stxlib_exception_current_type_name() noexcept {
    using namespace stxlib::exceptions;
    const ThreadExceptions thread = thread_exceptions();
    if (thread.handled == nullptr || (*thread.handled).shared == nullptr) return nullptr;
    const char* const result = type_name((*(*thread.handled).shared).type);
    return result;
}

stxlib::usize stxlib_exception_current_trace(stxlib::uptr* const addresses, const stxlib::usize capacity) noexcept {
    using namespace stxlib::exceptions;
    const ThreadExceptions thread = thread_exceptions();
    if (thread.handled == nullptr || (*thread.handled).shared == nullptr) return 0;
    const Shared& shared = *(*thread.handled).shared;
    const stxlib::usize kept = shared.trace_count.load(std::memory_order_acquire);
    const stxlib::usize count = kept < capacity ? kept : capacity;
    for (stxlib::usize index = 0; index < count; ++index) addresses[index] = shared.trace[index];
    return count;
}

} // extern "C"

#endif
