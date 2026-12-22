// Walking the whole stack, other modules' frames included, for a report:
// _Unwind_Backtrace and _Unwind_GetIP, which STXlib's own trace
// (../posix/trace_posix.cpp) and the sanitizers' runtimes call. An exception
// never takes this walk. They are here because the archive member that
// defines them (libunwind.a) also defines _Unwind_Resume, which is ours.

#include "hosted/exceptions/symbols_itanium.hpp"

#if defined(STXLIB_OWN_EXCEPTIONS) && !defined(_MSC_VER)

#include "stxlib/detail/early_exit.hpp"

extern "C" {

// Called by _Unwind_Backtrace's entry (entries_<arch>.S) with its caller's
// registers. The first frame visited is that caller.
__attribute__((visibility("hidden"))) int stxlib_exception_walk_from(int (*const visit)(void*, void*), void* const argument, void* const unused,
                               stxlib::exceptions::Context* const context) noexcept {
    using namespace stxlib::exceptions;
    static_cast<void>(unused);
    constexpr int end_of_stack = 5; // _URC_END_OF_STACK
    constexpr int stopped = 3;      // _URC_FATAL_PHASE1_ERROR: the visitor asked to stop
    Module module{};
    while ((*context).address != 0) {
        {
            STXLIB_EARLY_EXIT_WHOLE("the walk keeps nothing outside its own frame");
            if (visit(context, argument) != 0) return stopped;
        }
        const stxlib::uptr inside = (*context).address - 1;
        if (inside < module.low || inside >= module.high) {
            if (!find_module(inside, module)) return end_of_stack;
        }
        Frame frame{};
        if (!find_frame(module, inside, frame) || !step_out(module, frame, *context)) return end_of_stack;
    }
    return end_of_stack;
}

stxlib::uptr _Unwind_GetIP(void* const context) noexcept {
    const stxlib::uptr result = (*static_cast<const stxlib::exceptions::Context*>(context)).address;
    return result;
}

} // extern "C"

#endif
