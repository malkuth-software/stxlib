// STXlib's MSVC C++ runtime on aarch64-pc-windows-msvc: the thunks through
// which the runtime calls foreign code while it handles an exception
// (frame_handler.cpp, structured_handler.cpp). thunks_x64.S is the x64 form;
// each thunk here has its own unwind entry and, where it guards, a language
// handler, so an exception passing through the thunk's frame reaches the
// runtime's guard.
//
// Calling convention and unwind data: Microsoft Learn, "Overview of ARM64
// ABI conventions" (x0-x7 arguments, x0 the result, x19-x28 and x29/x30
// nonvolatile, x16/x17 intra-procedure scratch) and "ARM64 exception
// handling" (.xdata unwind codes save_regp_x, save_regp, save_fplr,
// alloc_s; the exception handler flag X, which .seh_handler sets). The
// .seh_* directives are LLVM 22.1.8's AArch64 spelling
// (llvm/lib/Target/AArch64/AsmParser/AArch64AsmParser.cpp).
//
// Why the funclet thunks load registers. On AArch64 a catch or cleanup
// funclet does not receive its parent's frame in an argument: it reads the
// parent's locals through x29 (the parent's frame pointer) and, when the
// parent realigns its stack, x19 (its base pointer), as they were when the
// parent's frame was left (LLVM 22.1.8 AArch64FrameLowering.cpp,
// getWinEHParentFrameOffset returns 0, and AArch64PrologueEpilogue.cpp:
// "SEH funclets are passed the frame pointer in X1. If the parent function
// uses the base register, then the base register is used directly"; test
// llvm/test/CodeGen/AArch64/wineh-try-catch.ll). The system gives those
// values in DISPATCHER_CONTEXT.NonVolatileRegisters
// (DISPATCHER_CONTEXT_NONVOLREG_ARM64: GpNvRegs[11] = x19..x29, then
// FpNvRegs[8] = d8..d15; winnt.h). So these thunks save their own
// x19-x30, load x19..x29 from that block, call, and restore. They never set
// x29 as their own frame pointer (no .seh_set_fp), so their unwind is
// stack-pointer based and does not read the x29 they load.
//
// Each call is followed by a nop, so the return address lies inside the
// body and not at the epilogue's first instruction, as on x64.

    .text

// void stxlib_msvc_call_guarded(target, first, second, third):
// calls target(first, second, third) under stxlib_msvc_terminate_guard.
// For ordinary functions (copy constructors, destructors), which need no
// parent registers.
    .globl  stxlib_msvc_call_guarded
    .def    stxlib_msvc_call_guarded
    .scl    2
    .type   32
    .endef
    .p2align 2
stxlib_msvc_call_guarded:
.seh_proc stxlib_msvc_call_guarded
    .seh_handler stxlib_msvc_terminate_guard, @except
    stp     x29, x30, [sp, #-16]!
    .seh_save_fplr_x 16
    .seh_endprologue
    mov     x16, x0
    mov     x0, x1
    mov     x1, x2
    mov     x2, x3
    blr     x16
    nop
    .seh_startepilogue
    ldp     x29, x30, [sp], #16
    .seh_save_fplr_x 16
    .seh_endepilogue
    ret
.seh_endproc

// The body both funclet thunks share: x16 = funclet, x0/x1 its arguments,
// x3 = the parent's GpNvRegs. Saves x19-x30 in a 96-byte frame, loads the
// parent's x19..x29, calls, restores.
.macro STXLIB_FUNCLET_THUNK name, guard=
    .globl  \name
    .def    \name
    .scl    2
    .type   32
    .endef
    .p2align 2
\name:
.seh_proc \name
.ifnb \guard
    .seh_handler \guard, @except
.endif
    stp     x19, x20, [sp, #-96]!
    .seh_save_regp_x x19, 96
    stp     x21, x22, [sp, #16]
    .seh_save_regp x21, 16
    stp     x23, x24, [sp, #32]
    .seh_save_regp x23, 32
    stp     x25, x26, [sp, #48]
    .seh_save_regp x25, 48
    stp     x27, x28, [sp, #64]
    .seh_save_regp x27, 64
    stp     x29, x30, [sp, #80]
    .seh_save_fplr 80
    .seh_endprologue
    mov     x16, x0
    mov     x0, x1
    mov     x1, x2
    ldp     x19, x20, [x3, #0]
    ldp     x21, x22, [x3, #16]
    ldp     x23, x24, [x3, #32]
    ldp     x25, x26, [x3, #48]
    ldp     x27, x28, [x3, #64]
    ldr     x29, [x3, #80]
    blr     x16
    nop
    .seh_startepilogue
    ldp     x29, x30, [sp, #80]
    .seh_save_fplr 80
    ldp     x27, x28, [sp, #64]
    .seh_save_regp x27, 64
    ldp     x25, x26, [sp, #48]
    .seh_save_regp x25, 48
    ldp     x23, x24, [sp, #32]
    .seh_save_regp x23, 32
    ldp     x21, x22, [sp, #16]
    .seh_save_regp x21, 16
    ldp     x19, x20, [sp], #96
    .seh_save_regp_x x19, 96
    .seh_endepilogue
    ret
.seh_endproc
.endm

// void stxlib_msvc_call_funclet_guarded(funclet, first, second, nonvolatiles):
// a C++ cleanup funclet, called with x0 = first, x1 = second and the
// parent's x19..x29, under stxlib_msvc_terminate_guard.
STXLIB_FUNCLET_THUNK stxlib_msvc_call_funclet_guarded, stxlib_msvc_terminate_guard

// void stxlib_msvc_call_funclet(funclet, first, second, nonvolatiles):
// the same without the guard, for an SEH __finally funclet (x0 = abnormal
// termination, x1 = the parent's frame pointer), whose exceptions the
// system dispatches as nested exceptions. No language handler: an
// exception passes through this frame.
STXLIB_FUNCLET_THUNK stxlib_msvc_call_funclet

// void* stxlib_msvc_call_catch(funclet, parent_establisher, record, nonvolatiles):
// calls the catch funclet with x1 = the parent's establisher frame and the
// parent's x19..x29, and returns the continuation address the funclet
// returns in x0, under stxlib_msvc_catch_guard.
//
// Frame (sp after the prologue, 128 bytes below the entry sp, which is
// this frame's establisher): +0 the parent's establisher frame, +8 the
// CatchRecord, +16 the cookie 0x5354584C43415443 ("STXLCATC",
// runtime_state.hpp), +24 padding, +32..+128 the saved x19-x30. The sp at
// the call is the funclet's establisher frame (an AArch64 establisher is
// the sp at function entry), so the frame handler finds the three values
// at the funclet's establisher +0, +8 and +16 (catch_frame_* in
// runtime_state.hpp), and the catch guard at its own establisher -128,
// -120 and -112.
    .globl  stxlib_msvc_call_catch
    .def    stxlib_msvc_call_catch
    .scl    2
    .type   32
    .endef
    .p2align 2
stxlib_msvc_call_catch:
.seh_proc stxlib_msvc_call_catch
    .seh_handler stxlib_msvc_catch_guard, @except, @unwind
    stp     x19, x20, [sp, #-96]!
    .seh_save_regp_x x19, 96
    stp     x21, x22, [sp, #16]
    .seh_save_regp x21, 16
    stp     x23, x24, [sp, #32]
    .seh_save_regp x23, 32
    stp     x25, x26, [sp, #48]
    .seh_save_regp x25, 48
    stp     x27, x28, [sp, #64]
    .seh_save_regp x27, 64
    stp     x29, x30, [sp, #80]
    .seh_save_fplr 80
    sub     sp, sp, #32
    .seh_stackalloc 32
    .seh_endprologue
    movz    x17, #0x5443
    movk    x17, #0x4341, lsl #16
    movk    x17, #0x584C, lsl #32
    movk    x17, #0x5354, lsl #48
    str     x1, [sp, #0]
    str     x2, [sp, #8]
    str     x17, [sp, #16]
    str     xzr, [sp, #24]
    mov     x16, x0
    mov     x0, xzr
    ldp     x19, x20, [x3, #0]
    ldp     x21, x22, [x3, #16]
    ldp     x23, x24, [x3, #32]
    ldp     x25, x26, [x3, #48]
    ldp     x27, x28, [x3, #64]
    ldr     x29, [x3, #80]
    blr     x16
    nop
    .seh_startepilogue
    add     sp, sp, #32
    .seh_stackalloc 32
    ldp     x29, x30, [sp, #80]
    .seh_save_fplr 80
    ldp     x27, x28, [sp, #64]
    .seh_save_regp x27, 64
    ldp     x25, x26, [sp, #48]
    .seh_save_regp x25, 48
    ldp     x23, x24, [sp, #32]
    .seh_save_regp x23, 32
    ldp     x21, x22, [sp, #16]
    .seh_save_regp x21, 16
    ldp     x19, x20, [sp], #96
    .seh_save_regp_x x19, 96
    .seh_endepilogue
    ret
.seh_endproc
