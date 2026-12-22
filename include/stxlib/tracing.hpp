#pragma once

// Function tracing, switched on by the program. Every unit built with
// -fstx-trace then records each traced function's entry and leaving with a
// time, per thread, keeping each thread's newest 65,536 events. While it is
// off a traced function costs one test at its entry and one where it
// leaves. tracing_marks.hpp says which functions are traced.

#include "stxlib/types.hpp"

#if !defined(_WIN32)
#define STXLIB_TRACE_API __attribute__((visibility("default")))
#elif defined(STXLIB_STATE_BUILDING)
#define STXLIB_TRACE_API __declspec(dllexport)
#elif defined(STXLIB_STATE_SHARED)
#define STXLIB_TRACE_API __declspec(dllimport)
#else
#define STXLIB_TRACE_API
#endif

namespace stxlib::trace {

// Calls of one function in one frame before it is muted for the rest of the
// run on that thread.
inline constexpr u32 default_call_limit = 400;

// Switches tracing on in every module of the program, those loaded later
// included. It stays on; functions already running are not recorded. False,
// with nothing changed, when its memory cannot be had, when it is already
// on, or when STXlib was built by a compiler that does not trace.
// call_limit 0: no function is muted.
[[nodiscard]] STXLIB_TRACE_API bool begin_trace(u32 call_limit = default_call_limit) noexcept;

// Starts the next frame: each function's calls are counted from nought.
STXLIB_TRACE_API void begin_trace_frame() noexcept;

// Events recorded so far on every thread, those since overwritten included.
[[nodiscard]] STXLIB_TRACE_API u64 trace_events_recorded() noexcept;

} // namespace stxlib::trace
