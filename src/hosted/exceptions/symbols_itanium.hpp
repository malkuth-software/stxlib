#pragma once

// The functions symbols_itanium.cpp defines for the compiler's calls and
// libc++, with the types they pass kept as plain addresses.

#include "hosted/exceptions/runtime.hpp"

extern "C" {
STXLIB_EXCEPTION_API void* __cxa_allocate_exception(stxlib::usize bytes) noexcept;
STXLIB_EXCEPTION_API void __cxa_free_exception(void* object) noexcept;
STXLIB_EXCEPTION_API void* __cxa_allocate_dependent_exception() noexcept;
STXLIB_EXCEPTION_API void __cxa_free_dependent_exception(void* dependent) noexcept;
STXLIB_EXCEPTION_API void* __cxa_init_primary_exception(void* object, void* type, void (*destroy)(void*)) noexcept;
STXLIB_EXCEPTION_API void* __cxa_get_exception_ptr(void* header) noexcept;
STXLIB_EXCEPTION_API void* __cxa_begin_catch(void* header) noexcept;
STXLIB_EXCEPTION_API void __cxa_end_catch();
[[noreturn]] STXLIB_EXCEPTION_API void __cxa_call_terminate(void* header) noexcept;
STXLIB_EXCEPTION_API void* __cxa_current_exception_type() noexcept;
STXLIB_EXCEPTION_API unsigned int __cxa_uncaught_exceptions() noexcept;
STXLIB_EXCEPTION_API bool __cxa_uncaught_exception() noexcept;
STXLIB_EXCEPTION_API void __cxa_increment_exception_refcount(void* object) noexcept;
STXLIB_EXCEPTION_API void __cxa_decrement_exception_refcount(void* object) noexcept;
STXLIB_EXCEPTION_API void* __cxa_current_primary_exception() noexcept;
STXLIB_EXCEPTION_API void __cxa_rethrow_primary_exception(void* object);
STXLIB_EXCEPTION_API bool stxlib_exception_current_is_forced_unwind() noexcept;

// The outside walk (outside_walk.cpp), by the unwinder's names.
STXLIB_EXCEPTION_API int _Unwind_Backtrace(int (*visit)(void* context, void* argument), void* argument) noexcept;
STXLIB_EXCEPTION_API stxlib::uptr _Unwind_GetIP(void* context) noexcept;
}
