// The parts of stxlib_state the engine needs, for the test on its own.
#include "hosted/trace/engine.hpp"
#include "hosted/trace/modules.hpp"

#include <cstdlib>

extern "C" { __attribute__((visibility("hidden"))) stxlib::u32 stx_trace_word = 0; }
namespace stxlib::trace {
namespace { constinit Trace trace{}; constinit thread_local void* place = nullptr; }
Trace& program_trace() noexcept { return trace; }
u64 thread_number() noexcept { return 0; }
void*& thread_place() noexcept { return place; }
bool start_trace(const u32 call_limit, i64) noexcept {
    trace.threads = static_cast<ThreadTrace*>(std::calloc(thread_capacity, sizeof(ThreadTrace)));
    trace.call_limit = call_limit;
    stx_trace_word = 1;
    return true;
}
}
