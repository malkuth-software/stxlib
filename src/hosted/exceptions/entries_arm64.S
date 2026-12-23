// The arm64 entries of the exception runtime (entries.h), for macOS, Linux
// and Windows. Offsets are Context's (runtime.hpp): x19 at 152, x30 at 240,
// the stack at 248, the address at 256, d8 at 264. Registers a call keeps:
// AAPCS64, sections 6.1.1 and 6.1.2 (the same on the three systems).

#include "hosted/exceptions/entries.h"

#if defined(STXLIB_OWN_EXCEPTIONS)

    .text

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
#if defined(__ELF__)
    .type   \symbol, %function
#endif
\symbol:
    .cfi_startproc
#endif
.endm

.macro STXLIB_END symbol
#if defined(_WIN32)
    .seh_endproc
#else
    .cfi_endproc
#if defined(__ELF__)
    .size   \symbol, . - \symbol
#endif
#endif
.endm

// `body` is called with the first three arguments untouched.
.macro STXLIB_ENTRY symbol, body
    STXLIB_BEGIN \symbol
    sub     sp, sp, #336
#if defined(_WIN32)
    .seh_stackalloc 336
    stp     x29, x30, [sp, #232]
    .seh_save_fplr 232
    .seh_endprologue
#else
    .cfi_def_cfa_offset 336
    stp     x29, x30, [sp, #232]
    .cfi_offset w29, -104
    .cfi_offset w30, -96
#endif
    stp     x19, x20, [sp, #152]
    stp     x21, x22, [sp, #168]
    stp     x23, x24, [sp, #184]
    stp     x25, x26, [sp, #200]
    stp     x27, x28, [sp, #216]
    add     x9, sp, #336
    stp     x9, x30, [sp, #248]
    stp     d8, d9, [sp, #264]
    stp     d10, d11, [sp, #280]
    stp     d12, d13, [sp, #296]
    stp     d14, d15, [sp, #312]
    mov     x3, sp
    bl      \body
.endm

.macro STXLIB_ENTRY_NO_RETURN symbol, body
    STXLIB_ENTRY \symbol, \body
    brk     #1
    STXLIB_END \symbol
.endm

    STXLIB_BEGIN STXLIB_NAME(stxlib_exception_restore)
#if defined(_WIN32)
    .seh_endprologue
#endif
    mov     x16, x0
    ldp     x19, x20, [x16, #152]
    ldp     x21, x22, [x16, #168]
    ldp     x23, x24, [x16, #184]
    ldp     x25, x26, [x16, #200]
    ldp     x27, x28, [x16, #216]
    ldp     x29, x30, [x16, #232]
    ldp     x9, x17, [x16, #248]
    ldp     d8, d9, [x16, #264]
    ldp     d10, d11, [x16, #280]
    ldp     d12, d13, [x16, #296]
    ldp     d14, d15, [x16, #312]
    ldp     x0, x1, [x16]
    mov     sp, x9
    br      x17
    STXLIB_END STXLIB_NAME(stxlib_exception_restore)
#if defined(__APPLE__)
    .private_extern _stxlib_exception_restore
#elif defined(__ELF__)
    .hidden stxlib_exception_restore
#endif

    STXLIB_ENTRY_NO_RETURN STXLIB_NAME(_Unwind_Resume), STXLIB_NAME(stxlib_exception_resume_from)
    STXLIB_ENTRY_VISIBILITY(_Unwind_Resume)
    STXLIB_ENTRY_NO_RETURN STXLIB_NAME(stxlib_exception_rethrow_captured), STXLIB_NAME(stxlib_exception_rethrow_captured_from)
    STXLIB_ENTRY_VISIBILITY(stxlib_exception_rethrow_captured)

#if defined(_WIN32)
    STXLIB_ENTRY_NO_RETURN __stx_throw, stxlib_exception_throw_from
    STXLIB_ENTRY_NO_RETURN __stx_rethrow, stxlib_exception_rethrow_from
#else
    STXLIB_ENTRY_NO_RETURN STXLIB_NAME(__cxa_throw), STXLIB_NAME(stxlib_exception_throw_from)
    STXLIB_ENTRY_VISIBILITY(__cxa_throw)
    STXLIB_ENTRY_NO_RETURN STXLIB_NAME(__cxa_rethrow), STXLIB_NAME(stxlib_exception_rethrow_from)
    STXLIB_ENTRY_VISIBILITY(__cxa_rethrow)

// The one entry that returns: its walk's result.
    STXLIB_ENTRY STXLIB_NAME(_Unwind_Backtrace), STXLIB_NAME(stxlib_exception_walk_from)
    ldp     x29, x30, [sp, #232]
    add     sp, sp, #336
    .cfi_def_cfa_offset 0
    .cfi_restore w29
    .cfi_restore w30
    ret
    STXLIB_END STXLIB_NAME(_Unwind_Backtrace)
    STXLIB_ENTRY_VISIBILITY(_Unwind_Backtrace)
#endif

#endif

#if defined(__ELF__)
    .section .note.GNU-stack, "", %progbits
#endif
