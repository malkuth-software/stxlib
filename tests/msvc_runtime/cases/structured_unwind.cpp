// A structured exception that an outer __except handles, unwinding through
// C++ frames compiled for synchronous exceptions (clang's default, /EHs).
// Learn ("/EH (Exception handling model)"): with /EHs, objects in scope are
// not destroyed for an asynchronous exception, even when it is handled. So
// no destructor of those frames runs, whether the exception is raised
// (RaiseException with a code of its own) or a fault (__builtin_trap, the
// trap a release check ends in). A C++ exception through the same frames
// still destroys their objects. The structured case ends in the unhandled
// filter, where nothing unwinds; this one reaches the unwind.

#include "case_support.hpp"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

namespace {

constexpr DWORD raised_code = 0xE0004321;

__declspec(noinline) void raise_code() {
    RaiseException(raised_code, EXCEPTION_NONCONTINUABLE, 0, nullptr);
}

__declspec(noinline) void fault() {
    __builtin_trap();
}

__declspec(noinline) void throw_int() {
    throw 5;
}

// Two objects in two states, both alive across the call that raises.
__declspec(noinline) void frame_over(void (*const inner)()) {
    Tracker outer("outer object");
    {
        Tracker nested("nested object");
        inner();
    }
    say("unreached");
}

int accept(const DWORD code) {
    const char* const seen = code == raised_code ? "the raised code" : "a fault";
    SAYF("filter sees %s", seen);
    return EXCEPTION_EXECUTE_HANDLER;
}

// No C++ object here: a function with __try may hold none.
void handled(void (*const inner)(), const char* const name) {
    __try {
        frame_over(inner);
    } __except (accept(_exception_code())) {
        SAYF("handled %s", name);
    }
}

} // namespace

int main() {
    handled(raise_code, "raised");
    handled(fault, "fault");
    try {
        frame_over(throw_int);
    } catch (const int value) {
        SAYF("caught C++ %d", value);
    }
    return 0;
}
