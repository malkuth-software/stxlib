// __C_specific_handler: the language handler for structured exception
// handling in C and C++ (__try with __except or __finally), which clang
// names as the personality of every function holding such a block on this
// target (clang/lib/CodeGen/CGException.cpp, EHPersonality::
// MSVC_C_specific_handler). Exported by vcruntime140.dll and ucrtbase.dll
// in Microsoft's runtime; supplied here so an image built without
// vcruntime needs neither.
//
// Its data (HandlerData; LLVM 22.1.8 llvm/lib/CodeGen/AsmPrinter/
// WinException.cpp, emitCSpecificHandlerTable and emitSEHActionsForRange):
// a 32-bit entry count, then 16-byte entries {BeginAddress, EndAddress,
// HandlerAddress, JumpTarget}, image-relative. An entry covers code from
// BeginAddress up to, not including, EndAddress. For __finally,
// HandlerAddress names the cleanup funclet and JumpTarget is 0; for
// __except, HandlerAddress names the filter function, or is 1 for a filter
// that always accepts, and JumpTarget is the code after the __except where
// the handler body starts. For each code range, LLVM writes the entries of
// every enclosing block, innermost first.
//
// Behaviour (Microsoft Learn, "x64 exception handling", the language
// handler's two calls; "try-except statement" and "try-finally statement"
// for what each block does):
// - Search (no unwind flag): the entries covering ControlPc, innermost
//   first. A __finally entry is skipped. A filter returning
//   EXCEPTION_CONTINUE_EXECUTION (negative) resumes at the fault;
//   EXCEPTION_CONTINUE_SEARCH (0) tries the next entry;
//   EXCEPTION_EXECUTE_HANDLER (positive) starts a target unwind to
//   JumpTarget in this frame, with the exception code as the value the
//   handler body finds in EAX (llvm.eh.exceptioncode reads it there), and
//   never returns.
// - Unwind: each covering __finally runs, innermost first, with abnormal
//   termination TRUE. In the target frame the walk stops at the __except
//   being entered (its JumpTarget is the unwind's TargetIp) or at a block
//   that also covers TargetIp (the continuation lies inside it, so it and
//   every outer block stay active). DISPATCHER_CONTEXT.ScopeIndex is set
//   past each __finally before it is called, so a collided unwind resumes
//   after it rather than running it twice.
//
// The filter is called as LONG filter(EXCEPTION_POINTERS*, establisher
// frame) and the __finally funclet as funclet(abnormal, establisher frame):
// the two arguments clang's outlined filter and finally functions take
// (the frame is how they reach the parent's locals, through
// llvm.eh.recoverfp). Both are foreign code; an exception they raise is
// dispatched as a nested exception by the system.
//
// On arm64 (Microsoft Learn, "ARM64 exception handling"; LLVM 22.1.8):
// - The PC is looked up at ControlPc - 4 when ControlPcIsUnwound is set,
//   for the reason frame_handler.cpp gives (the scope entries' labels are
//   unadjusted, WinException.cpp emitSEHActionsForRange).
// - The second argument of a filter and of a __finally funclet is the
//   parent's frame pointer x29, not the establisher frame: clang's filters
//   recover the parent's frame from it (llvm.eh.recoverfp returns it
//   unchanged on AArch64), and a __finally funclet's prologue copies x1
//   into x29 ("SEH funclets are passed the frame pointer in X1",
//   AArch64PrologueEpilogue.cpp; test seh-finally.ll). The value is the
//   frame's x29 from DISPATCHER_CONTEXT.NonVolatileRegisters. A parent that
//   realigns its stack reaches its locals through x19 instead, which the
//   __finally funclet reads directly, so the funclet is called through
//   stxlib_msvc_call_funclet (thunks_arm64.S), which loads the parent's
//   x19..x29. A filter of such a parent gets x29 as well; LLVM itself
//   leaves that case open (its FIXME in AArch64 eh.recoverfp lowering).
//
// Compiled without exceptions; it never unwinds itself except through the
// RtlUnwindEx call that enters an __except body.

#include "system_interim.h"

#include "stxlib/types.hpp"

#if defined(_M_ARM64)
// thunks_arm64.S: calls funclet(first, second) with x19..x29 loaded from
// nonvolatiles.
extern "C" void stxlib_msvc_call_funclet(const void* funclet, void* first, void* second, const stxlib::u64* nonvolatiles);
#endif

namespace stxlib::msvc_runtime {

namespace {

struct ScopeEntry final {
    u32 begin;
    u32 end;
    u32 handler;
    u32 target;
};

struct ScopeTable final {
    u32 count;
    ScopeEntry entries[1];
};

static_assert(sizeof(ScopeEntry) == 16, "LLVM writes 16-byte scope entries");

// HandlerAddress 1: an __except whose filter is the constant
// EXCEPTION_EXECUTE_HANDLER.
constexpr u32 filter_accepts_all = 1;
// JumpTarget 0: a __finally.
constexpr u32 no_target = 0;
constexpr u64 abnormal_termination = 1;

using Filter = LONG (*)(EXCEPTION_POINTERS* pointers, u64 establisher);
using Termination = void (*)(u64 abnormal, u64 establisher);

#if defined(_M_ARM64)
// GpNvRegs (x19..x29) opens DISPATCHER_CONTEXT_NONVOLREG_ARM64; x29 is its
// eleventh entry.
constexpr u32 frame_pointer_index = 10;

const u64* frame_nonvolatiles(const DISPATCHER_CONTEXT& dispatcher) {
    if (dispatcher.NonVolatileRegisters == nullptr) __fastfail(FAST_FAIL_FATAL_APP_EXIT);
    const u64* const result = reinterpret_cast<const u64*>(dispatcher.NonVolatileRegisters);
    return result;
}
#endif

// The image offset of the PC the frame is in (frame_handler.cpp, frame_pc).
u32 frame_offset(const DISPATCHER_CONTEXT& dispatcher) {
    u64 pc = dispatcher.ControlPc;
#if defined(_M_ARM64)
    if (dispatcher.ControlPcIsUnwound) pc = pc - 4;
#endif
    const u32 result = static_cast<u32>(pc - dispatcher.ImageBase);
    return result;
}

// What a filter and a __finally funclet take as their second argument.
u64 frame_argument(const DISPATCHER_CONTEXT& dispatcher, const u64 establisher) {
#if defined(_M_ARM64)
    static_cast<void>(establisher);
    const u64 result = frame_nonvolatiles(dispatcher)[frame_pointer_index];
    return result;
#else
    static_cast<void>(dispatcher);
    return establisher;
#endif
}

bool covers(const ScopeEntry& entry, const u32 offset) {
    const bool inside = offset >= entry.begin && offset < entry.end;
    return inside;
}

EXCEPTION_DISPOSITION search(EXCEPTION_RECORD& record, CONTEXT& context, const DISPATCHER_CONTEXT& dispatcher, const u64 establisher) {
    const ScopeTable& table = *static_cast<const ScopeTable*>(dispatcher.HandlerData);
    const u64 image_base = dispatcher.ImageBase;
    const u32 pc = frame_offset(dispatcher);
    EXCEPTION_POINTERS pointers{&record, &context};
    for (u32 index = 0; index < table.count; ++index) {
        const ScopeEntry& entry = table.entries[index];
        if (!covers(entry, pc)) continue;
        if (entry.target == no_target) continue;
        LONG verdict = EXCEPTION_EXECUTE_HANDLER;
        if (entry.handler != filter_accepts_all) {
            const Filter filter = reinterpret_cast<Filter>(image_base + entry.handler);
            verdict = filter(&pointers, frame_argument(dispatcher, establisher));
        }
        if (verdict < 0) return ExceptionContinueExecution;
        if (verdict == 0) continue;
        // Enters the __except body; RtlUnwindEx uses the context as scratch
        // and does not return here.
        CONTEXT unwind_context{};
        void* const continuation = reinterpret_cast<void*>(image_base + entry.target);
        void* const code = reinterpret_cast<void*>(static_cast<uptr>(record.ExceptionCode));
        RtlUnwindEx(reinterpret_cast<void*>(establisher), continuation, &record, code, &unwind_context, dispatcher.HistoryTable);
        __fastfail(FAST_FAIL_FATAL_APP_EXIT);
    }
    return ExceptionContinueSearch;
}

EXCEPTION_DISPOSITION unwind(const EXCEPTION_RECORD& record, DISPATCHER_CONTEXT& dispatcher, const u64 establisher) {
    const ScopeTable& table = *static_cast<const ScopeTable*>(dispatcher.HandlerData);
    const u64 image_base = dispatcher.ImageBase;
    const u32 pc = frame_offset(dispatcher);
#if defined(_M_ARM64)
    // Compared as given: an __except's JumpTarget equals it exactly.
    const u32 target = static_cast<u32>(dispatcher.TargetPc - image_base);
#else
    const u32 target = static_cast<u32>(dispatcher.TargetIp - image_base);
#endif
    const bool target_frame = (record.ExceptionFlags & EXCEPTION_TARGET_UNWIND) != 0;
    for (u32 index = dispatcher.ScopeIndex; index < table.count; ++index) {
        const ScopeEntry& entry = table.entries[index];
        if (!covers(entry, pc)) continue;
        if (target_frame) {
            if (covers(entry, target)) break;
            if (entry.target != no_target && entry.target == target) break;
        }
        if (entry.target != no_target) continue;
        dispatcher.ScopeIndex = index + 1;
#if defined(_M_ARM64)
        const void* const funclet = reinterpret_cast<const void*>(image_base + entry.handler);
        void* const frame = reinterpret_cast<void*>(frame_argument(dispatcher, establisher));
        stxlib_msvc_call_funclet(funclet, reinterpret_cast<void*>(abnormal_termination), frame, frame_nonvolatiles(dispatcher));
#else
        const Termination termination = reinterpret_cast<Termination>(image_base + entry.handler);
        termination(abnormal_termination, establisher);
#endif
    }
    return ExceptionContinueSearch;
}

} // namespace

} // namespace stxlib::msvc_runtime

extern "C" EXCEPTION_DISPOSITION __C_specific_handler(EXCEPTION_RECORD* const record, void* const establisher_frame,
                                                     CONTEXT* const context, void* const dispatcher_context) {
    DISPATCHER_CONTEXT& dispatcher = *static_cast<DISPATCHER_CONTEXT*>(dispatcher_context);
    const stxlib::u64 establisher = reinterpret_cast<stxlib::u64>(establisher_frame);
    const DWORD unwinding = (*record).ExceptionFlags & (EXCEPTION_UNWINDING | EXCEPTION_EXIT_UNWIND);
    EXCEPTION_DISPOSITION result = ExceptionContinueSearch;
    if (unwinding == 0) {
        result = stxlib::msvc_runtime::search(*record, *context, dispatcher, establisher);
    } else {
        result = stxlib::msvc_runtime::unwind(*record, dispatcher, establisher);
    }
    return result;
}

static_assert(__is_same(decltype(&__C_specific_handler), PEXCEPTION_ROUTINE));
