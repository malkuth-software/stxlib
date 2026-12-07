#pragma once

// The MSVC C++ runtime's per-thread state, the active-catch record, and the
// entry points the runtime's own files share.
//
// Ownership and lifetime. A thread's state is two values kept in two TLS
// slots this runtime allocates once per runtime instance (TlsAlloc; one
// instance per program in the shared form, one per module in the static
// form): the uncaught-exception count and the innermost active catch. No
// block is allocated, so a thread's exit releases nothing. Each active
// catch is a CatchRecord that lives in the frame of the routine that runs
// the catch (frame_handler.cpp, run_catch), linked from the slot while the
// catch body runs; the record is unlinked before that frame returns, and
// unlinked by the catch guard when an exception leaves the body.
//
// Every function here is compiled without exceptions and never unwinds
// itself; foreign code (copy constructors, destructors, cleanup and catch
// funclets) runs only through the guarded thunks (thunks_x64.S,
// thunks_arm64.S).

#include "msvc_abi.hpp"

#include "stxlib/types.hpp"

#include "system_interim.h"

namespace stxlib::msvc_runtime {

// The exception a catch handles: a copy of its record's fields, enough to
// raise it again (`throw;`, rethrow_exception) and to destroy its object.
struct HandledException final {
    u32 code;                            // cxx_exception_code, or a structured exception's code (-EHa)
    u32 flags;
    u32 parameter_count;
    ULONG_PTR parameters[EXCEPTION_MAXIMUM_PARAMETERS];
};

[[nodiscard]] bool is_cxx_exception(const EXCEPTION_RECORD& record) noexcept;
[[nodiscard]] bool is_cxx_exception(const HandledException& exception) noexcept;
[[nodiscard]] void* exception_object(const HandledException& exception) noexcept;
[[nodiscard]] const ThrowInfo* exception_throw_info(const HandledException& exception) noexcept;
[[nodiscard]] uptr exception_image_base(const HandledException& exception) noexcept;
void copy_handled_exception(const EXCEPTION_RECORD& record, HandledException& out) noexcept;

// Checked in the catch thunk's frame and in each record, so a frame not
// run by this runtime is never read as one.
inline constexpr u64 catch_record_cookie = 0x5354584C43415443ull; // "STXLCATC"
// A record whose catch an exception has left (the catch guard).
inline constexpr u64 ended_catch_cookie = 0x5354584C454E4445ull; // "STXLENDE"

// Where the catch thunk keeps the record and the cookie: from the catch
// funclet's homed parent frame pointer (its establisher frame plus
// HandlerType::parent_frame_offset), and from the catch thunk's own
// establisher frame (the catch guard's). On x64 the funclet homes RDX in
// the thunk's home area, whose frame holds the record 24 and the cookie 32
// bytes above that slot (thunks_x64.S). On arm64 parent_frame_offset is 0
// and the thunk stores the parent's establisher frame, the record and the
// cookie at the sp of its call, which is the funclet's establisher frame,
// 128 bytes below the thunk's own (thunks_arm64.S).
#if defined(_M_ARM64)
inline constexpr i64 catch_frame_record = 8;
inline constexpr i64 catch_frame_cookie = 16;
inline constexpr i64 catch_guard_record = -120;
inline constexpr i64 catch_guard_cookie = -112;
// DISPATCHER_CONTEXT_NONVOLREG_ARM64's GpNvRegs: x19..x29.
inline constexpr u32 nonvolatile_gp_count = 11;
inline constexpr u32 nonvolatile_frame_pointer = 10;
#else
inline constexpr i64 catch_frame_record = 24;
inline constexpr i64 catch_frame_cookie = 32;
inline constexpr i64 catch_guard_record = 32;
inline constexpr i64 catch_guard_cookie = 40;
#endif

struct CatchRecord final {
    u64 cookie;
    HandledException exception;
    // The state of the catch funclet frame this record's catch runs, while
    // a catch nested in that funclet is active (frame_handler.cpp); else
    // no_state_override.
    i64 callee_state;
    // Set by `throw;` inside this catch: an exception leaving the body may
    // be the same object, which then lives on.
    bool rethrown;
    CatchRecord* outer;                  // the next active catch outward, or null
};

// --- the per-thread state (runtime_state.cpp) ----------------------------
[[nodiscard]] i32 uncaught_count() noexcept;
void add_uncaught(i32 change) noexcept;
[[nodiscard]] CatchRecord* innermost_catch() noexcept;
void set_innermost_catch(CatchRecord* record) noexcept;

// True when `object` is the object of an active catch other than `except`.
[[nodiscard]] bool object_still_handled(const void* object, const CatchRecord* except) noexcept;

// --- termination (terminate.cpp) ------------------------------------------
// std::terminate through the C library's handler (the UCRT's terminate,
// which runs the handler set_terminate installed and then aborts).
[[noreturn]] void terminate_now() noexcept;
// A broken invariant of the tables or of this runtime: no handler runs.
[[noreturn]] void fail_fast() noexcept;

// --- raising (throw.cpp) -----------------------------------------------------
[[noreturn]] void raise_handled(const HandledException& exception) noexcept;

// --- objects (frame_handler.cpp) ----------------------------------------------
// Destroys a C++ exception's object through its ThrowInfo's destructor,
// guarded (a destructor that throws terminates).
void destroy_exception_object(const HandledException& exception) noexcept;
// Copies `source` (the exact type, catchable type entry 0) into `destination`.
void copy_exception_object(const CatchableType& type, uptr image_base, void* destination, void* source) noexcept;
[[nodiscard]] const CatchableType* exact_catchable_type(const ThrowInfo& info, uptr image_base) noexcept;

// --- the C++ library's hooks (cxx_hooks.cpp, compiled with exceptions) -----
[[noreturn]] void raise_bad_cast();
[[noreturn]] void raise_bad_typeid();
// A std::bad_alloc object in static storage and its ThrowInfo, for an
// exception_ptr that could not be allocated.
[[nodiscard]] void* bad_alloc_object(const ThrowInfo** info) noexcept;

} // namespace stxlib::msvc_runtime

// --- read by STXlib's exception recorder (throw.cpp) ---------------------------
extern "C" const char* stxlib_msvc_current_exception_type_name();

// --- the thunks (thunks_x64.S, thunks_arm64.S) ------------------------------------
extern "C" {
// Calls target(first, second, third) under the terminate guard: an
// exception that would leave `target` terminates.
void stxlib_msvc_call_guarded(const void* target, void* first, void* second, void* third);
#if defined(_M_ARM64)
// Calls a funclet with x0 = first, x1 = second and x19..x29 loaded from
// `nonvolatiles` (DISPATCHER_CONTEXT_NONVOLREG_ARM64's GpNvRegs, the parent
// frame's registers), under the terminate guard (C++ cleanups) or with no
// handler (SEH __finally funclets).
void stxlib_msvc_call_funclet_guarded(const void* funclet, void* first, void* second, const stxlib::u64* nonvolatiles);
void stxlib_msvc_call_funclet(const void* funclet, void* first, void* second, const stxlib::u64* nonvolatiles);
// Calls the catch funclet with x1 = the parent's establisher frame and the
// parent's x19..x29, keeping the parent's establisher frame, `record` and
// the cookie at the funclet's establisher frame +0, +8 and +16 under the
// catch guard; returns the continuation address the funclet returns.
void* stxlib_msvc_call_catch(const void* funclet, stxlib::uptr parent_establisher, stxlib::msvc_runtime::CatchRecord* record,
                             const stxlib::u64* nonvolatiles);
#else
// Calls the catch funclet with RDX = the parent's establisher frame,
// keeping `record` at [frame + 32] and the cookie at [frame + 40] under the
// catch guard; returns the continuation address the funclet returns.
void* stxlib_msvc_call_catch(const void* funclet, stxlib::uptr parent_establisher, stxlib::msvc_runtime::CatchRecord* record);
#endif

EXCEPTION_DISPOSITION stxlib_msvc_terminate_guard(EXCEPTION_RECORD* record, void* establisher_frame, CONTEXT* context,
                                                  void* dispatcher_context);
EXCEPTION_DISPOSITION stxlib_msvc_catch_guard(EXCEPTION_RECORD* record, void* establisher_frame, CONTEXT* context,
                                              void* dispatcher_context);
}
