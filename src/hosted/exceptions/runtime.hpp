#pragma once

// STXlib's exception runtime, shared by every platform (README.md beside
// this file). One thrown object with its trace, held by a count; one Flight
// for each throw of it; a search that touches nothing, then the cleanups.
//
// The parts, and which file supplies each:
//   core.cpp            records, throwing, catching, capturing, stopping
//   catch_table.cpp     the compiler's catch table (the Itanium LSDA)
//   frames_*.cpp        finding a function's unwind entry, and leaving it
//   types_*.cpp         whether a catch clause takes a thrown type
//   entries_*.S         the entries that need the thrower's registers
//   symbols_*.cpp       the names the compiler and the C++ library call
//   host_*.cpp          storage, the thread's record, writing, ending
//
// Everything here is compiled without exceptions and never throws. What it
// calls that is not ours: the thrown object's destructor and the program's
// terminate handler, each with no invariant broken.

#include "hosted/exceptions/selection.hpp"

#include "stxlib/types.hpp"

#include <atomic>
#include <cstddef>

// What other images of the program call: exported when they share one
// runtime, else private to the image that holds it.
#if defined(_WIN32)
#define STXLIB_EXCEPTION_API // stxlib_msvc_runtime_stx.def lists the exports
#elif defined(STXLIB_STATE_SHARED)
#define STXLIB_EXCEPTION_API __attribute__((visibility("default")))
#else
#define STXLIB_EXCEPTION_API __attribute__((visibility("hidden")))
#endif

namespace stxlib::exceptions {

// ---- the registers a call preserves ----------------------------------------------
// entries_<arch>.S knows these offsets; the static_asserts below hold them.

#if defined(__aarch64__) || defined(_M_ARM64)
struct Context final {
    u64 x[31];      // x0 to x30; only x19 to x30 are kept across a call
    u64 stack;
    u64 address;    // where the frame continues
    u64 d[8];       // the low halves of v8 to v15
};
static_assert(offsetof(Context, stack) == 248 && offsetof(Context, address) == 256 && offsetof(Context, d) == 264);
#else
// Windows' register numbers: rax rcx rdx rbx rsp rbp rsi rdi r8 to r15.
inline constexpr u32 stack_register = 4;
struct Context final {
    u64 general[16];
    u64 address;
    u64 unused;
    alignas(16) u64 xmm[10][2]; // xmm6 to xmm15, which only Windows preserves
};
static_assert(offsetof(Context, address) == 128 && offsetof(Context, xmm) == 144);
#endif

[[nodiscard]] inline uptr stack_of(const Context& context) noexcept {
#if defined(__aarch64__) || defined(_M_ARM64)
    return context.stack;
#else
    return context.general[stack_register];
#endif
}

// ---- frames (frames_*.cpp) ----------------------------------------------------------

// One loaded image as the walk needs it. A walk keeps the last one it found,
// since neighbouring frames are usually in the same image. It is never kept
// between walks: an image with a frame on this stack cannot be unloaded,
// but any other may be, at any time.
struct Module final {
    uptr low{0};                 // the addresses it covers, [low, high)
    uptr high{0};
    uptr base{0};                // what its tables' offsets are relative to
    const Byte* table{nullptr};  // .pdata, __unwind_info or .eh_frame_hdr
    usize table_bytes{0};
    const Byte* dwarf{nullptr};  // Mach-O only: __eh_frame
    uptr handler{0};             // PE only: our personality as this image names it
    bool ours{false};            // linked with our toolchain, to this very runtime
};

// What the image says about the function holding an address.
struct Frame final {
    uptr start{0};                 // the function's first byte: catch tables count from it
    const Byte* catches{nullptr};  // the catch table, when the handler is ours
    const Byte* unwind{nullptr};   // the entry, in the platform's own form
    u32 encoding{0};               // an entry small enough to be a number
};

#if defined(_WIN32)
struct ProcessRuntime;
// The runtime the program's own image reaches and that image's terminate,
// when the program is ours; else nulls.
struct ProgramRuntime final {
    const ProcessRuntime* runtime{nullptr};
    void (*terminate)(){nullptr};
};
[[nodiscard]] ProgramRuntime find_program_runtime() noexcept;
#endif
// The image holding `address`; false when none does.
[[nodiscard]] bool find_module(uptr address, Module& module) noexcept;
// The entry for the function holding `address`; false when the image has none.
[[nodiscard]] bool find_frame(const Module& module, uptr address, Frame& frame) noexcept;
// Moves `context` from this frame to its caller's; false when the entry
// cannot be read. An address of 0 afterwards is the end of the stack.
[[nodiscard]] bool step_out(const Module& module, const Frame& frame, Context& context) noexcept;
// The stack pointer the frame's landing pads expect: without the arguments
// pushed for the call it is in. 0 when the entry cannot be read.
#if defined(__x86_64__) && !defined(_WIN32)
[[nodiscard]] uptr landing_stack(const Frame& frame, const Context& context) noexcept;
#else
// Room for a call's arguments is part of the frame here.
[[nodiscard]] inline uptr landing_stack(const Frame&, const Context& context) noexcept { return stack_of(context); }
#endif

enum class FrameOwner : u8 {
    ours = 0,
    foreign = 1,    // another image's, or the end of the stack
    unreadable = 2, // in an image of ours, but with no entry: a defect of ours
};

// The frame a context stands in. Every context in a walk was left by a
// call, so its address is the one after that call; the byte before it is
// inside the call, and is what the tables are asked for. For the same
// reason a walk never meets a frame in the middle of its prologue or
// epilogue.
[[nodiscard]] FrameOwner find_owner(Module& module, const Context& context, Frame& frame) noexcept;

// ---- types (types_*.cpp) --------------------------------------------------------------

// A thrown type as its compiler describes it: a ThrowInfo with the image it
// lies in (Microsoft's object ABI), or a std::type_info (Itanium's), where
// the image is not needed.
struct ThrownType final {
    const void* information{nullptr};
    uptr image{0};
};

// Whether the clause takes the type; if so, the pointer its handler
// receives. `clause_image` is the image of the catching function.
[[nodiscard]] bool clause_takes(const void* clause, uptr clause_image, const ThrownType& type, void* object,
                                void*& received) noexcept;
// The type's encoded name, in static storage of the throwing image.
[[nodiscard]] const char* type_name(const ThrownType& type) noexcept;

// ---- records (core.cpp) -----------------------------------------------------------------

inline constexpr usize trace_capacity = 32;

// One thrown object. The object follows its first Flight, which follows
// this, in one block. Never copied: a captured exception is one pointer to
// this and a count.
struct alignas(16) Shared final {
    std::atomic<i64> references;
    ThrownType type;
    void (*destroy)(void*);
    void* object;
    usize object_bytes;
    u32 reserve_slot;                // from Reserve::take, 0 for the heap
    std::atomic<u32> first_flight_busy;
    std::atomic<u32> trace_count;
    uptr trace[trace_capacity];      // where it was first thrown, innermost first
};

// The four words before the object, which the Itanium ABI calls
// _Unwind_Exception: a landing pad is given their address, and generated
// code finds the object after them. Another unwinder reads the first two.
struct Header final {
    u64 owner;                       // our_exception, or another runtime's mark
    void (*release)(int reason, Header* header);
    u64 unused[2];
};
static_assert(sizeof(Header) == 32);

// "STXCXX", then the vendor-neutral "\0\1" of this layout.
inline constexpr u64 our_exception = 0x5354584358580001ull;

// One throw on its way to a handler, then the handlers it is in. A captured
// exception can be in flight on several threads: the first takes the Flight
// that lies before the object, the others get one of their own.
struct alignas(16) Flight final {
    Shared* shared;          // null for an exception that is not ours
    Flight* below;           // what this thread was handling before
    void* received;          // the handler's pointer; for a foreign one, its Header
    uptr handler_stack;      // the frame the search chose
    uptr handler_function;
    uptr landing;            // where that frame takes it
    i64 selector;
    i32 handlers;            // active catches; negative while one rethrows
    u16 first;               // 1: lies in the Shared block
    u16 reserve_slot;
    Header header;
};
static_assert(offsetof(Flight, header) + sizeof(Header) == sizeof(Flight), "the object follows the header");

// ---- the thread's record (host_*.cpp) -----------------------------------------------------

struct ThreadExceptions final {
    Flight* handled{nullptr};  // the innermost exception in a handler
    // Sent to a handler that has not begun: what a noexcept function's stop names.
    Flight* landing{nullptr};
    u32 uncaught{0};
    u32 stopping{0};           // set once a stop has begun on this thread
};

[[nodiscard]] ThreadExceptions thread_exceptions() noexcept;
void set_thread_exceptions(const ThreadExceptions& thread) noexcept;

// One exception's block: from the heap, or from the reserve (`slot` is then
// not 0); null when both are out.
[[nodiscard]] void* take_own_block(usize bytes, u32& slot) noexcept;
void drop_own_block(void* block, u32 slot) noexcept;

#if defined(_WIN32)
// Every image of ours may link its own static copy of this runtime. The
// copies run the same code; what a process must have once is this: the
// threads' records and the blocks' storage. In a program of ours all copies
// use the program's, so an exception crosses between its images. In another
// toolchain's program each copy uses its own, and our libraries there are
// foreign to each other.
struct ProcessRuntime final {
    ThreadExceptions (*thread)() noexcept;
    void (*set_thread)(const ThreadExceptions& thread) noexcept;
    void* (*take)(usize bytes, u32& slot) noexcept;
    void (*drop)(void* block, u32 slot) noexcept;
};
[[nodiscard]] const ProcessRuntime& process_runtime() noexcept;
[[nodiscard]] bool in_program_of_ours() noexcept;
#endif

// Storage aligned to 16, from STXlib's allocator; null when there is none.
[[nodiscard]] void* allocate_storage(usize bytes) noexcept;
void release_storage(void* block) noexcept;
void write_error(const char* text, usize count) noexcept;
// Calls the program's terminate handler; ends the process when there is
// none or it returns.
[[noreturn]] void run_terminate_handler() noexcept;
[[noreturn]] void end_process() noexcept;

// ---- the catch table (catch_table.cpp) -------------------------------------------------------

enum class CatchKind : u8 {
    nothing = 0,
    cleanup = 1,
    handler = 2,
    forbidden = 3,  // the call may not throw: noexcept
    unreadable = 4, // an encoding no compiler of ours writes
};

struct Catch final {
    CatchKind kind{CatchKind::nothing};
    uptr landing{0};
    i64 selector{0};
    void* received{nullptr};
};

// What the frame does with an exception that leaves the call before
// `address`. With no `shared` the exception is another runtime's, which only
// a catch-all takes.
[[nodiscard]] Catch look_up(const Module& module, const Frame& frame, uptr address, const Shared* shared) noexcept;

// ---- throwing, catching, capturing (core.cpp) ---------------------------------------------------

[[nodiscard]] Flight& flight_of(Header* header) noexcept;
[[nodiscard]] Shared& shared_of(void* object) noexcept;
[[nodiscard]] inline bool is_ours(const Header& header) noexcept { return header.owner == our_exception; }

// Room for an object of `bytes`, with one reference and its first Flight
// claimed. Always succeeds: with no memory left and the reserve full, stops.
[[nodiscard]] void* allocate_object(usize bytes) noexcept;
// Gives the room back without destroying the object, which never existed.
void free_object(void* object) noexcept;

// The bodies of __cxa_begin_catch and __cxa_end_catch.
[[nodiscard]] void* begin_catch(Header* header) noexcept;
void end_catch() noexcept;

[[noreturn]] void raise(Flight& flight, Context& thrower) noexcept;
[[noreturn]] void resume(Flight& flight, Context& context) noexcept;
[[noreturn]] void rethrow_handled(Context& context) noexcept;
[[noreturn]] void rethrow_captured(Shared* shared, Context& context) noexcept;

// Calls foreign code that may not throw (guarded.cpp, the runtime's one file
// compiled with exceptions): an exception leaving it stops the program.
void call_guarded(void (*function)(void*), void* argument) noexcept;
void call_guarded(void (*function)()) noexcept;

// The exception the thread is handling, with a reference for the caller;
// null when there is none or it is another runtime's.
[[nodiscard]] Shared* capture_current() noexcept;
void retain(Shared* shared) noexcept;
void release(Shared* shared) noexcept;

// Writes why, the exception and its trace; then the terminate handler. The
// stack is as it was: nothing has been unwound.
[[noreturn]] void stop(const char* why, Flight* flight) noexcept;
// std::terminate, called by the program or by a noexcept function's pad.
[[noreturn]] void terminate_program() noexcept;

// Another runtime's exception (symbols_itanium.cpp; Windows has none, since
// our handler lets none in). Both hand it back to that runtime's unwinder.
[[noreturn]] void resume_foreign(Header* header) noexcept;
[[noreturn]] void rethrow_foreign(Header* header) noexcept;

} // namespace stxlib::exceptions

extern "C" {
// Loads every register of `context` and continues at its address.
[[noreturn]] void stxlib_exception_restore(const stxlib::exceptions::Context* context) noexcept;

// Called by the entries with the thrower's registers.
[[noreturn]] void stxlib_exception_throw_from(void* object, const void* type, void (*destroy)(void*),
                                              stxlib::exceptions::Context* context) noexcept;
[[noreturn]] void stxlib_exception_rethrow_from(void*, void*, void*, stxlib::exceptions::Context* context) noexcept;
[[noreturn]] void stxlib_exception_resume_from(void* header, void*, void*,
                                               stxlib::exceptions::Context* context) noexcept;
[[noreturn]] void stxlib_exception_rethrow_captured_from(void* captured, void*, void*,
                                                         stxlib::exceptions::Context* context) noexcept;

// What STXlib's exception recorder asks (../cxx_runtime/current_exception.cpp):
// the handled exception's encoded type name, or null, and the trace of its
// first throw.
STXLIB_EXCEPTION_API const char* stxlib_exception_current_type_name() noexcept;
STXLIB_EXCEPTION_API stxlib::usize stxlib_exception_current_trace(stxlib::uptr* addresses,
                                                                  stxlib::usize capacity) noexcept;
}
