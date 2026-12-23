// What the compiler, libc++ and the C library's unwinder call on ELF and
// Mach-O: the exception members of libc++abi and _Unwind_Resume, by the
// Itanium C++ ABI's names (Exception Handling, level II), and libc++abi's
// additions to them. Supplying every one of them keeps the archives' own
// members out of the link; the rest of libc++abi (guards, dynamic_cast, the
// demangler, type_info) stays. A name missed here shows as a duplicate
// symbol at the link, never as two runtimes.
//
// __cxa_throw, __cxa_rethrow and _Unwind_Resume need the caller's registers
// and are in entries_<arch>.S.
//
// Another runtime's exceptions. On Apple an Objective-C exception
// (NSException) is thrown by the system's C++ runtime and carried by its
// unwinder; our frames answer as its own do: cleanups run, catch (...)
// takes it, a C++ type never does. On ELF the C library cancels a thread
// the same way (a forced unwind, which no frame may keep), and a foreign
// C++ exception stops the program in its search phase, with a report.

#include "hosted/exceptions/itanium.hpp"
#include "hosted/exceptions/symbols_itanium.hpp"

#if defined(STXLIB_OWN_EXCEPTIONS) && !defined(_MSC_VER)

#include "stxlib/detail/early_exit.hpp"

#include <dlfcn.h>

namespace stxlib::exceptions {

namespace {

// --- the system's unwinder -----------------------------------------------------------

// The functions of the unwinder that carries another runtime's exception.
// A context it passes to our personality is its own, so it is read with its
// own functions, never with this runtime's.
struct SystemUnwinder final {
    uptr (*instruction)(void* context);
    uptr (*function_start)(void* context);
    const Byte* (*catch_table)(void* context);
    void (*set_register)(void* context, int index, uptr value);
    void (*set_instruction)(void* context, uptr value);
    void (*resume)(Header* header);
    int (*rethrow)(Header* header);
};

template <typename Function>
void find_symbol(void* const library, const char* const name, Function& out) noexcept {
    STXLIB_EARLY_EXIT_NONE("dlsym neither unwinds nor calls back");
    out = reinterpret_cast<Function>(dlsym(library, name));
}

// Asked of the loader on each use; only another runtime's exception does.
SystemUnwinder system_unwinder() noexcept {
#if defined(__APPLE__)
    void* const library = RTLD_NEXT; // after our own image: the system's libunwind, which every program has
#else
    // The C library loads it for a cancelled thread, and a foreign C++
    // runtime brings it; it is never loaded here.
    STXLIB_EARLY_EXIT_NONE("dlopen of a loaded library runs no initialiser");
    void* const library = dlopen("libgcc_s.so.1", RTLD_LAZY | RTLD_NOLOAD);
    if (library == nullptr) stop("an exception came from an unwinder this program does not know", nullptr);
#endif
    SystemUnwinder found{};
    find_symbol(library, "_Unwind_GetIP", found.instruction);
    find_symbol(library, "_Unwind_GetRegionStart", found.function_start);
    find_symbol(library, "_Unwind_GetLanguageSpecificData", found.catch_table);
    find_symbol(library, "_Unwind_SetGR", found.set_register);
    find_symbol(library, "_Unwind_SetIP", found.set_instruction);
    find_symbol(library, "_Unwind_Resume", found.resume);
    find_symbol(library, "_Unwind_Resume_or_Rethrow", found.rethrow);
    if (found.instruction == nullptr || found.function_start == nullptr || found.catch_table == nullptr ||
        found.set_register == nullptr || found.set_instruction == nullptr || found.resume == nullptr ||
        found.rethrow == nullptr) {
        stop("the system's unwinder lacks a function its exceptions need", nullptr);
    }
    return found;
}

// _Unwind_Action and _Unwind_Reason_Code.
constexpr int searching = 1;
constexpr int forced = 8;
constexpr int reason_handler_found = 6;
constexpr int reason_install_context = 7;
constexpr int reason_continue = 8;

// The registers a landing pad reads: the exception and the selector.
#if defined(__aarch64__)
constexpr int exception_register = 0; // x0
constexpr int selector_register = 1;  // x1
#else
constexpr int exception_register = 0; // rax
constexpr int selector_register = 1;  // rdx, DWARF's number
#endif

} // namespace

// The system unwinder's functions find their caller's frame themselves; the
// runtime's own frames between are ordinary ones without cleanups.
void resume_foreign(Header* const header) noexcept {
    STXLIB_EARLY_EXIT_WHOLE("this runtime holds nothing for the exception while its cleanup runs");
    system_unwinder().resume(header);
    stop("the system's unwinder could not go on with an exception", nullptr);
}

void rethrow_foreign(Header* const header) noexcept {
    STXLIB_EARLY_EXIT_WHOLE("the thread's record already says the exception is rethrown");
    static_cast<void>(system_unwinder().rethrow(header));
    stop("nothing catches another runtime's exception that our code rethrew", nullptr);
}

} // namespace stxlib::exceptions

extern "C" {

// The system's unwinder asks this for our frames. Our own exceptions do not
// come this way, but for one an Objective-C @catch or @finally took and
// threw on: the system's runtime then carries it.
int __gxx_personality_v0(const int version, const int actions, const stxlib::u64 exception_class,
                         stxlib::exceptions::Header* const header, void* const context) {
    using namespace stxlib::exceptions;
    static_cast<void>(version);
    static_cast<void>(exception_class); // the header repeats it
    const SystemUnwinder system = system_unwinder();
    const bool ours = is_ours(*header);
    Frame frame{};
    frame.start = system.function_start(context);
    frame.catches = system.catch_table(context);
    const Module module{}; // only the Microsoft ABI's clauses need the image
    Flight* const flight = ours ? &flight_of(header) : nullptr;
    const Catch found = look_up(module, frame, system.instruction(context), ours ? (*flight).shared : nullptr);
    if (found.kind == CatchKind::unreadable) stop("one of our catch tables could not be read", flight);
    if (found.kind == CatchKind::nothing) return reason_continue;
    if (found.kind == CatchKind::forbidden) {
        stop((actions & forced) != 0 ? "a cancelled thread unwound into a function declared noexcept"
                                     : "another runtime's exception would leave a function declared noexcept",
             flight);
    }
    if ((actions & searching) != 0) {
        if (found.kind == CatchKind::cleanup) return reason_continue;
#if !defined(__APPLE__)
        if (!ours) stop("another runtime threw a C++ exception into our code", nullptr);
#endif
        if (ours) (*flight).received = found.received;
        return reason_handler_found;
    }
    system.set_register(context, exception_register, reinterpret_cast<stxlib::uptr>(header));
    system.set_register(context, selector_register, static_cast<stxlib::uptr>(found.selector));
    system.set_instruction(context, found.landing);
    return reason_install_context;
}

#if defined(__APPLE__)
// The same question for a frame of Objective-C++, which names this routine.
// The system's own answers for its exceptions, whose clauses name classes.
// It knows ours only as a foreign one, which no C++ clause takes, so one
// that an @finally or an @throw passed on would miss every catch of its type
// in an Objective-C++ function. CMakeLists.txt puts this library ahead of
// libobjc in every link.
int __objc_personality_v0(const int version, const int actions, const stxlib::u64 exception_class,
                          stxlib::exceptions::Header* const header, void* const context) {
    using namespace stxlib::exceptions;
    if (is_ours(*header)) {
        const int answer = __gxx_personality_v0(version, actions, exception_class, header, context);
        return answer;
    }
    const Personality systems = find_systems_objective_c();
    if (systems == nullptr) stop("an Objective-C exception came, and the system's Objective-C runtime is absent", nullptr);
    const int answer = systems(version, actions, exception_class, header, context);
    return answer;
}
#endif

void* __cxa_allocate_exception(const stxlib::usize bytes) noexcept {
    void* const result = stxlib::exceptions::allocate_object(bytes);
    return result;
}

// The thrown object's own constructor threw.
void __cxa_free_exception(void* const object) noexcept {
    stxlib::exceptions::free_object(object);
}

// Itanium's dependent exceptions are this runtime's second Flights, which
// it makes itself; nothing outside libc++abi asks for one.
void* __cxa_allocate_dependent_exception() noexcept {
    stxlib::exceptions::stop("a dependent exception was asked for, which this runtime has none of", nullptr);
}
void __cxa_free_dependent_exception(void* const dependent) noexcept {
    static_cast<void>(dependent);
}

// For std::make_exception_ptr: the object is described and not in flight.
// The first exception_ptr takes the first reference.
void* __cxa_init_primary_exception(void* const object, void* const type, void (*const destroy)(void*)) noexcept {
    using namespace stxlib::exceptions;
    Shared& shared = shared_of(object);
    shared.type = ThrownType{type, 0};
    shared.destroy = destroy;
    shared.references.store(0, std::memory_order_relaxed);
    shared.first_flight_busy.store(0, std::memory_order_release);
    return &shared;
}

void stxlib_exception_throw_from(void* const object, const void* const type, void (*const destroy)(void*),
                                 stxlib::exceptions::Context* const context) noexcept {
    using namespace stxlib::exceptions;
    Shared& shared = shared_of(object);
    shared.type = ThrownType{type, 0};
    shared.destroy = destroy;
    raise(*reinterpret_cast<Flight*>(static_cast<stxlib::Byte*>(object) - sizeof(Flight)), *context);
}

void* __cxa_get_exception_ptr(void* const header) noexcept {
    using namespace stxlib::exceptions;
    void* const result = flight_of(static_cast<Header*>(header)).received;
    return result;
}

void* __cxa_begin_catch(void* const header) noexcept {
    using namespace stxlib::exceptions;
    void* const result = begin_catch(static_cast<Header*>(header));
    return result;
}

void __cxa_end_catch() {
    stxlib::exceptions::end_catch();
}

void __cxa_call_terminate(void* const header) noexcept {
    if (header != nullptr) static_cast<void>(__cxa_begin_catch(header));
    stxlib::exceptions::terminate_program();
}

void* __cxa_current_exception_type() noexcept {
    using namespace stxlib::exceptions;
    const ThreadExceptions thread = thread_exceptions();
    if (thread.handled == nullptr || (*thread.handled).shared == nullptr) return nullptr;
    void* const result = const_cast<void*>((*(*thread.handled).shared).type.information);
    return result;
}

unsigned int __cxa_uncaught_exceptions() noexcept {
    const unsigned int result = stxlib::exceptions::thread_exceptions().uncaught;
    return result;
}

bool __cxa_uncaught_exception() noexcept {
    return __cxa_uncaught_exceptions() != 0;
}

// std::exception_ptr holds the object's address.
void __cxa_increment_exception_refcount(void* const object) noexcept {
    if (object != nullptr) stxlib::exceptions::retain(&stxlib::exceptions::shared_of(object));
}

void __cxa_decrement_exception_refcount(void* const object) noexcept {
    if (object != nullptr) stxlib::exceptions::release(&stxlib::exceptions::shared_of(object));
}

void* __cxa_current_primary_exception() noexcept {
    const stxlib::exceptions::Shared* const shared = stxlib::exceptions::capture_current();
    return shared == nullptr ? nullptr : (*shared).object;
}

// entries_<arch>.S; it does not return.
[[noreturn]] void stxlib_exception_rethrow_captured(void* captured);

void __cxa_rethrow_primary_exception(void* const object) {
    if (object == nullptr) return; // libc++ terminates
    stxlib_exception_rethrow_captured(&stxlib::exceptions::shared_of(object));
}

// Whether the handler this thread is in took the C library's forced unwind,
// whose class is 0 (glibc's nptl/unwind.c says so; core/exception_shadow.cpp).
bool stxlib_exception_current_is_forced_unwind() noexcept {
    using namespace stxlib::exceptions;
    const ThreadExceptions thread = thread_exceptions();
    if (thread.handled == nullptr || (*thread.handled).shared != nullptr) return false;
    return (*static_cast<const Header*>((*thread.handled).received)).owner == 0;
}

} // extern "C"

// --- the handlers [support.exception] and [support.dynamic] keep -------------------------------

namespace {

using Handler = void (*)();

static_assert(std::atomic<Handler>::is_always_lock_free, "atomic of a function pointer must be lock-free");

constinit std::atomic<Handler> terminate_handler{nullptr};
constinit std::atomic<Handler> new_handler{nullptr};

} // namespace

namespace stxlib::exceptions {

void run_terminate_handler() noexcept {
    const Handler handler = terminate_handler.load(std::memory_order_acquire);
    if (handler != nullptr) call_guarded(handler);
    end_process();
}

} // namespace stxlib::exceptions

// Declared as libc++'s <exception> and <new> declare them, which are not
// included here: they also declare the functions above, in libc++abi's types.
namespace std {

STXLIB_EXCEPTION_API void terminate() noexcept __attribute__((noreturn));
STXLIB_EXCEPTION_API Handler set_terminate(Handler handler) noexcept;
STXLIB_EXCEPTION_API Handler get_terminate() noexcept;
STXLIB_EXCEPTION_API Handler set_new_handler(Handler handler) noexcept;
STXLIB_EXCEPTION_API Handler get_new_handler() noexcept;

void terminate() noexcept {
    stxlib::exceptions::terminate_program();
}

Handler set_terminate(const Handler handler) noexcept {
    const Handler previous = terminate_handler.exchange(handler, std::memory_order_acq_rel);
    return previous;
}

Handler get_terminate() noexcept {
    const Handler current = terminate_handler.load(std::memory_order_acquire);
    return current;
}

Handler set_new_handler(const Handler handler) noexcept {
    const Handler previous = new_handler.exchange(handler, std::memory_order_acq_rel);
    return previous;
}

Handler get_new_handler() noexcept {
    const Handler current = new_handler.load(std::memory_order_acquire);
    return current;
}

} // namespace std

#endif
