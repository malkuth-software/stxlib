// std::make_exception_ptr on the Microsoft object ABI: libc++ hands over an
// object and its ThrowInfo, and the runtime makes the one copy the captured
// exception keeps. Compiled with exceptions, since the copy may throw; then
// the result is that exception instead ([propagation]p8).

#include "hosted/exceptions/runtime.hpp"

#if defined(STXLIB_OWN_EXCEPTIONS) && defined(_MSC_VER)

#include "hosted/exceptions/microsoft.hpp"

namespace stxlib::exceptions {

Shared* capture_copy(const void* const object, const msvc_runtime::ThrowInfo& info) noexcept {
    const ThrownType type = thrown_type_of(info);
    const msvc_runtime::CatchableType& exact = exact_type(type);
    void* const copy = allocate_object(static_cast<usize>(exact.size));
    const Byte* const constructor = msvc_runtime::resolve(type.image, exact.copy_constructor);
    try {
        if (constructor == nullptr) {
            __builtin_memcpy(copy, object, static_cast<usize>(exact.size));
        } else if ((exact.properties & msvc_runtime::catchable_has_virtual_bases) != 0) {
            // The extra argument says the object is complete: it builds its virtual bases.
            reinterpret_cast<void (*)(void*, const void*, int)>(reinterpret_cast<uptr>(constructor))(copy, object, 1);
        } else {
            reinterpret_cast<void (*)(void*, const void*)>(reinterpret_cast<uptr>(constructor))(copy, object);
        }
    } catch (...) {
        free_object(copy);
        return capture_current();
    }
    Shared& shared = shared_of(copy);
    shared.type = type;
    shared.destroy = destructor_of(type);
    shared.first_flight_busy.store(0, std::memory_order_release); // it is not in flight
    return &shared;
}

} // namespace stxlib::exceptions

#endif
