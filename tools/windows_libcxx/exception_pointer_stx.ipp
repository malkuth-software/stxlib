// The STXlib static Windows runtime owns the exception record. LLVM 23
// supplies the pointer-sized class, its inline moves, swap and equality.
// Compiled only inside the pinned libc++ exception.cpp on the Microsoft ABI.
#include <exception>

namespace stxlib::msvc_runtime {
void* capture_current() noexcept;
void* capture_object(const void*, const void*) noexcept;
void retain_exception(void*) noexcept;
void release_exception(void*) noexcept;
[[noreturn]] void rethrow_captured(void*);
} // namespace stxlib::msvc_runtime

namespace std {
static_assert(sizeof(exception_ptr) == sizeof(void*));

exception_ptr::~exception_ptr() noexcept {
    stxlib::msvc_runtime::release_exception(__ptr_);
}

exception_ptr::exception_ptr(const exception_ptr& source) noexcept : __ptr_(source.__ptr_) {
    stxlib::msvc_runtime::retain_exception(__ptr_);
}

exception_ptr& exception_ptr::operator=(const exception_ptr& source) noexcept {
    // The outgoing exception's destructor may itself hold the source.
    // Publish the retained incoming block before dropping that reference.
    if (__ptr_ != source.__ptr_) {
        void* const old = __ptr_;
        stxlib::msvc_runtime::retain_exception(source.__ptr_);
        __ptr_ = source.__ptr_;
        stxlib::msvc_runtime::release_exception(old);
    }
    return *this;
}

exception_ptr exception_ptr::__from_native_exception_pointer(void* block) noexcept {
    exception_ptr result;
    stxlib::msvc_runtime::retain_exception(block);
    result.__ptr_ = block;
    return result;
}

exception_ptr __copy_exception_ptr(void* object, const void* info) {
    exception_ptr result;
    result.__ptr_ = stxlib::msvc_runtime::capture_object(object, info);
    return result;
}

exception_ptr current_exception() noexcept {
    exception_ptr result;
    result.__ptr_ = stxlib::msvc_runtime::capture_current();
    return result;
}

[[noreturn]] void rethrow_exception(exception_ptr value) {
#if !__is_target_vendor(stx) // there the runtime stops the program and says why, as on every platform
    if (!value) {
        throw bad_exception();
    }
#endif
    stxlib::msvc_runtime::rethrow_captured(value.__ptr_);
}
nested_exception::nested_exception() noexcept : __ptr_(current_exception()) {}

nested_exception::~nested_exception() noexcept {}

[[noreturn]] void nested_exception::rethrow_nested() const {
    if (!__ptr_) {
        terminate();
    }
    rethrow_exception(__ptr_);
}
} // namespace std
