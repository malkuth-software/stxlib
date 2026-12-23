// The runtime's one file compiled with exceptions: calls of foreign code
// that may not throw. The functions are noexcept, so an exception leaving
// the call finds their terminate pad, and the program stops with a report
// instead of losing the exception among the runtime's own frames.

#include "hosted/exceptions/runtime.hpp"

#if defined(STXLIB_OWN_EXCEPTIONS)

#include "stxlib/detail/early_exit.hpp"

namespace stxlib::exceptions {

void call_guarded(void (*const function)(void*), void* const argument) noexcept {
    STXLIB_EARLY_EXIT_WHOLE("the callers hold no lock, and the object is no longer named by any record");
    function(argument);
}

void call_guarded(void (*const function)()) noexcept {
    STXLIB_EARLY_EXIT_WHOLE("the thread's record is complete before a handler is called");
    function();
}

} // namespace stxlib::exceptions

#endif
