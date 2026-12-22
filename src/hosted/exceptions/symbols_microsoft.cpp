// What the compiler and the C++ library call on <arch>-stx-windows-msvc.
// clang's names: __stx_throw(object, ThrowInfo), __stx_rethrow(), the
// Itanium __cxa_* functions its landing pads use, _Unwind_Resume and the
// personality. The first two and _Unwind_Resume need the caller's registers
// and are in entries_<arch>.S, which calls the *_from functions.

#include "hosted/exceptions/microsoft.hpp"

#if defined(STXLIB_OWN_EXCEPTIONS) && defined(_MSC_VER)

#include "hosted/windows/msvc_runtime/runtime_state.hpp"

namespace {

// Any variable of this runtime would do: its address tells runtimes apart.
constinit const stxlib::u8 runtime_identity = 1;

} // namespace

namespace stxlib::exceptions {

// No other runtime's exception enters our code here: the personality below
// stops the program in the search. What reaches these is a damaged header.
void resume_foreign(Header* const header) noexcept {
    static_cast<void>(header);
    stop("a cleanup went on with something that is not an exception of ours", nullptr);
}

void rethrow_foreign(Header* const header) noexcept {
    static_cast<void>(header);
    stop("a bare throw found something that is not an exception of ours", nullptr);
}

} // namespace stxlib::exceptions

extern "C" {

const void* stxlib_exception_runtime_identity() noexcept {
    return &runtime_identity;
}

void* __cxa_allocate_exception(const stxlib::usize bytes) noexcept {
    void* const result = stxlib::exceptions::allocate_object(bytes);
    return result;
}

// The thrown object's own constructor threw.
void __cxa_free_exception(void* const object) noexcept {
    stxlib::exceptions::free_object(object);
}

void stxlib_exception_throw_from(void* const object, const void* const type, void (*const destroy)(void*),
                                 stxlib::exceptions::Context* const context) noexcept {
    using namespace stxlib::exceptions;
    static_cast<void>(destroy); // the ThrowInfo names it
    Shared& shared = shared_of(object);
    shared.type = thrown_type_of(*static_cast<const stxlib::msvc_runtime::ThrowInfo*>(type));
    shared.destroy = destructor_of(shared.type);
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

int __uncaught_exceptions() {
    const int result = static_cast<int>(stxlib::exceptions::thread_exceptions().uncaught);
    return result;
}

// The system asks our frames about its own exceptions: faults, and what a
// module of another toolchain raises. We take none: our handlers catch what
// our code throws. The one it must not pass silently is another C++
// runtime's exception thrown straight into our code: our frames would be
// left without their destructors, or the program would die far from here.
int __stx_personality_v1(void* const record, void* const frame, void* const context, void* const dispatcher) noexcept {
    static_cast<void>(frame);
    static_cast<void>(context);
    static_cast<void>(dispatcher);
    const EXCEPTION_RECORD& raised = *static_cast<const EXCEPTION_RECORD*>(record);
    constexpr DWORD unwinding = 0x66; // EXCEPTION_UNWINDING, EXIT_UNWIND, TARGET_UNWIND, COLLIDED_UNWIND
    if ((raised.ExceptionFlags & unwinding) == 0 && stxlib::msvc_runtime::is_cxx_exception(raised)) {
        stxlib::exceptions::stop("another runtime threw a C++ exception into our code", nullptr);
    }
    return ExceptionContinueSearch;
}

// STXlib's exception recorder (../cxx_runtime/current_exception.cpp).
const char* stxlib_msvc_current_exception_type_name() {
    const char* const result = stxlib_exception_current_type_name();
    return result;
}

// std::exception_ptr's entry with a captured exception (entries_<arch>.S).
[[noreturn]] void stxlib_exception_rethrow_captured(void* captured);

} // extern "C"

namespace stxlib::msvc_runtime {

bool is_cxx_exception(const EXCEPTION_RECORD& record) noexcept {
    const bool result = record.ExceptionCode == cxx_exception_code && record.NumberParameters >= 3 &&
                        record.ExceptionInformation[0] >= cxx_exception_magic &&
                        record.ExceptionInformation[0] <= cxx_exception_magic_newest;
    return result;
}

// What libc++'s exception_ptr calls (tools/windows_libcxx/
// exception_pointer_stx.ipp, which both runtimes serve). A captured
// exception is one pointer and a count; it is never copied. The parameters
// carry no top-level const, which the Microsoft decoration would encode.
void* capture_current() noexcept {
    exceptions::Shared* const result = exceptions::capture_current();
    return result;
}

void* capture_object(const void* object, const void* info) noexcept {
    if (object == nullptr || info == nullptr) return nullptr;
    exceptions::Shared* const result = exceptions::capture_copy(object, *static_cast<const ThrowInfo*>(info));
    return result;
}

void retain_exception(void* captured) noexcept {
    exceptions::retain(static_cast<exceptions::Shared*>(captured));
}

void release_exception(void* captured) noexcept {
    exceptions::release(static_cast<exceptions::Shared*>(captured));
}

[[noreturn]] void rethrow_captured(void* captured) {
    stxlib_exception_rethrow_captured(captured);
}

} // namespace stxlib::msvc_runtime

#endif
