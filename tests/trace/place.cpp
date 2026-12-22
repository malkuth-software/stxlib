// The parts of stxlib_state the engine needs, for the test on its own.
#include "hosted/trace/engine.hpp"
extern "C" { __attribute__((visibility("hidden"))) stxlib::u32 stx_trace_word = 0; }
namespace stxlib::trace {
namespace { constinit Trace trace{}; constinit thread_local void* place = nullptr; }
Trace& program_trace() noexcept { return trace; }
void*& thread_place() noexcept { return place; }
}
