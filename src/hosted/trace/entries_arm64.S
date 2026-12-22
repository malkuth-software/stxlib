// The arm64 entries of function tracing, for macOS, Linux and Windows. The
// compiler's pass (-fstx-trace) branches here only while tracing is on
// (engine.hpp). Every register but x16 and x17 is kept: the caller's
// arguments, its result, and what a caller with an unusual convention
// expects kept. The engine is compiled without vector registers, so those
// need no saving.

#if defined(__APPLE__)
#define STXLIB_NAME(name) _##name
#else
#define STXLIB_NAME(name) name
#endif

.macro STXLIB_BEGIN symbol
    .p2align 2
    .globl  \symbol
#if defined(_WIN32)
    .def    \symbol
    .scl    2
    .type   32
    .endef
\symbol:
    .seh_proc \symbol
#else
#if defined(__APPLE__)
    .private_extern \symbol
#else
    .hidden \symbol
    .type   \symbol, %function
#endif
\symbol:
    .cfi_startproc
#endif
.endm

.macro STXLIB_END
#if defined(_WIN32)
    .seh_endproc
#else
    .cfi_endproc
#endif
.endm

// 192 bytes: x29, x30, x0 to x15 and x17. The engine leaves x18 alone.
.macro STXLIB_SAVE
#if defined(_WIN32)
    stp     x29, x30, [sp, #-192]!
    .seh_save_fplr_x 192
    mov     x29, sp
    .seh_set_fp
    .seh_endprologue
#else
    stp     x29, x30, [sp, #-192]!
    .cfi_def_cfa_offset 192
    .cfi_offset w29, -192
    .cfi_offset w30, -184
    mov     x29, sp
#endif
    stp     x0, x1, [sp, #16]
    stp     x2, x3, [sp, #32]
    stp     x4, x5, [sp, #48]
    stp     x6, x7, [sp, #64]
    stp     x8, x9, [sp, #80]
    stp     x10, x11, [sp, #96]
    stp     x12, x13, [sp, #112]
    stp     x14, x15, [sp, #128]
    str     x17, [sp, #144]
.endm

.macro STXLIB_RESTORE
    ldp     x0, x1, [sp, #16]
    ldp     x2, x3, [sp, #32]
    ldp     x4, x5, [sp, #48]
    ldp     x6, x7, [sp, #64]
    ldp     x8, x9, [sp, #80]
    ldp     x10, x11, [sp, #96]
    ldp     x12, x13, [sp, #112]
    ldp     x14, x15, [sp, #128]
    ldr     x17, [sp, #144]
    ldp     x29, x30, [sp], #192
#if !defined(_WIN32)
    .cfi_def_cfa_offset 0
    .cfi_restore w29
    .cfi_restore w30
#endif
.endm

    .text

STXLIB_BEGIN STXLIB_NAME(stx_trace_enter)
    STXLIB_SAVE
    mov     x0, x17
    add     x1, sp, #192
    bl      STXLIB_NAME(stxlib_trace_entered)
    STXLIB_RESTORE
    br      x17
STXLIB_END

STXLIB_BEGIN STXLIB_NAME(stx_trace_leave)
    STXLIB_SAVE
    add     x0, sp, #192
    bl      STXLIB_NAME(stxlib_trace_left)
    STXLIB_RESTORE
    ret
STXLIB_END

STXLIB_BEGIN STXLIB_NAME(stx_trace_leave_to)
    STXLIB_SAVE
    add     x0, sp, #192
    bl      STXLIB_NAME(stxlib_trace_left)
    STXLIB_RESTORE
    br      x17
STXLIB_END

#if defined(__ELF__)
    .section .note.GNU-stack, "", %progbits
#endif
#if defined(__APPLE__)
    .subsections_via_symbols
#endif
