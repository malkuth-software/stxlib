#pragma once

// Function tracing (README.md beside this file). The compiler's pass
// (-fstx-trace) makes each traced function test its module's
// stx_trace_word at entry and where it leaves; while the word is not zero
// the function goes through entries_<arch>.S to the engine here, which
// keeps each thread's open functions and writes its events.
//
// The engine runs between any two instructions of a program, so it takes no
// lock, allocates nothing and uses no vector register. Its memory is one
// block its starter supplies before any word is set. Its atomic operations
// are the compiler's: the C++ library's header needs vector registers.

#include "state/api.hpp"
#include "stxlib/types.hpp"

namespace stxlib::trace {

enum class EventKind : u8 {
    entered = 1,
    returned = 2,
    // Left without returning: an exception, longjmp or a tail call the pass
    // could not mark. Its time is that of the thread's next event.
    abandoned = 3,
    // The function was entered more often in one frame than its limit; no
    // later call of it on this thread is recorded.
    muted = 4,
    // The thread began to wait, and went on (wait.hpp). `subject` is the
    // innermost open function, or 0.
    waiting = 5,
    resumed = 6,
    fact = 7, // a named fact: `subject` is the name's address
};

// 24 bytes. `subject` is the address of a function's body, which no image
// places above 2^56, with the kind in its top byte. `stamp` is the event's
// place plus one, written last (release) and cleared first (engine.cpp,
// write_event), so a reader takes an event only when the stamp it reads
// before and after the fields is the place it expected (modules.cpp,
// read_thread): never one half written, never a later lap's.
struct Event final {
    u64 ticks;
    u64 subject_and_kind;
    u64 stamp;
};
static_assert(sizeof(Event) == 24);

struct OpenFunction final {
    uptr stack;   // the stack pointer at its entry
    u64 subject;  // its body; the highest bit is set when it is not recorded
};

struct CallCount final {
    u64 subject;
    u32 frame;
    u32 calls; // muted_calls once muted
    u64 total; // every call since the trace began, the muted ones too
};

inline constexpr usize event_capacity = 65536;  // a thread's newest events, 1.5 MiB
inline constexpr usize open_capacity = 1024;    // deeper functions are counted, not kept
inline constexpr usize count_capacity = 16384;
inline constexpr usize count_probes = 8;
inline constexpr usize thread_capacity = 64;
inline constexpr u32 muted_calls = u32_max;

struct alignas(64) ThreadTrace final {
    u64 written;               // events ever written; the newest event_capacity are kept
    u32 claimed;               // 1 once a thread has it
    u32 open_count;
    u64 deep;                  // functions open past open_capacity now
    u64 thread;                // the thread's identity, or 0
    u64 too_deep;              // functions entered past open_capacity
    u64 uncounted;             // calls whose function had no place in `counts`
    OpenFunction open[open_capacity];
    CallCount counts[count_capacity];
    Event events[event_capacity];
};

struct Trace final {
    ThreadTrace* threads{nullptr};
    u32 frame{1};
    u64 threads_refused{0};
    u32 call_limit{0};
    u64 begin_ticks{0};
    i64 begin_nanoseconds{0};
};

// The program's one trace, in stxlib_state.
[[nodiscard]] STXLIB_STATE_API Trace& program_trace() noexcept;

// The calling thread's place in it, or null; and where that is kept.
[[nodiscard]] void*& thread_place() noexcept;

// The calling thread's ThreadIdentity, or 0 while it has none.
[[nodiscard]] u64 thread_number() noexcept;

[[nodiscard]] inline u64 ticks_now() noexcept {
    u64 result = 0;
#if defined(__aarch64__) || defined(_M_ARM64)
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(result));
#else
    u32 low = 0;
    u32 high = 0;
    __asm__ volatile("rdtsc" : "=a"(low), "=d"(high));
    result = (static_cast<u64>(high) << 32) | low;
#endif
    return result;
}

} // namespace stxlib::trace

// What entries_<arch>.S calls, from every module.
extern "C" {
STXLIB_STATE_API void stxlib_trace_entered(stxlib::u64 body, stxlib::uptr stack) noexcept;
STXLIB_STATE_API void stxlib_trace_left(stxlib::uptr stack) noexcept;
STXLIB_STATE_API void stxlib_trace_left_frame(stxlib::uptr stack) noexcept;
}
