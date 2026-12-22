// The x64 entries of the exception runtime (entries.h), for Linux and
// Windows. Offsets are Context's (runtime.hpp), 32 bytes above the stack
// pointer, which on Windows is the callee's home area: rbx at 24, rsp at 32,
// rbp at 40, rsi at 48, rdi at 56, r12 at 96, the address at 128, xmm6 at
// 144. Registers a call keeps: System V x86-64 ABI, figure 3.4; Microsoft
// Learn, "x64 calling convention" (rsi, rdi and xmm6 to xmm15 as well).
// Those System V does not keep are saved there too, which costs nothing and
// keeps one body.

#include "hosted/exceptions/entries.h"

#if defined(STXLIB_OWN_EXCEPTIONS)

    .intel_syntax noprefix
    .text

.macro STXLIB_BEGIN symbol
    .p2align 4
    .globl  \symbol
#if defined(_WIN32)
    .def    \symbol
    .scl    2
    .type   32
    .endef
\symbol:
    .seh_proc \symbol
#else
    .type   \symbol, @function
\symbol:
    .cfi_startproc
#endif
.endm

.macro STXLIB_END symbol
#if defined(_WIN32)
    .seh_endproc
#else
    .cfi_endproc
    .size   \symbol, . - \symbol
#endif
.endm

// 344 bytes: the Context, the home area, and the eight that realign the
// stack a call left. The first three arguments are untouched.
.macro STXLIB_ENTRY symbol, body
    STXLIB_BEGIN \symbol
    sub     rsp, 344
#if defined(_WIN32)
    .seh_stackalloc 344
    .seh_endprologue
#else
    .cfi_def_cfa_offset 352
#endif
    mov     [rsp + 32 + 24], rbx
    mov     [rsp + 32 + 40], rbp
    mov     [rsp + 32 + 48], rsi
    mov     [rsp + 32 + 56], rdi
    mov     [rsp + 32 + 96], r12
    mov     [rsp + 32 + 104], r13
    mov     [rsp + 32 + 112], r14
    mov     [rsp + 32 + 120], r15
    lea     rax, [rsp + 352]
    mov     [rsp + 32 + 32], rax
    mov     rax, [rsp + 344]
    mov     [rsp + 32 + 128], rax
#if defined(_WIN32)
    movaps  [rsp + 32 + 144], xmm6
    movaps  [rsp + 32 + 160], xmm7
    movaps  [rsp + 32 + 176], xmm8
    movaps  [rsp + 32 + 192], xmm9
    movaps  [rsp + 32 + 208], xmm10
    movaps  [rsp + 32 + 224], xmm11
    movaps  [rsp + 32 + 240], xmm12
    movaps  [rsp + 32 + 256], xmm13
    movaps  [rsp + 32 + 272], xmm14
    movaps  [rsp + 32 + 288], xmm15
    lea     r9, [rsp + 32]
#else
    lea     rcx, [rsp + 32]
#endif
    call    \body
.endm

.macro STXLIB_ENTRY_NO_RETURN symbol, body
    STXLIB_ENTRY \symbol, \body
    ud2
    STXLIB_END \symbol
.endm

    STXLIB_BEGIN stxlib_exception_restore
#if defined(_WIN32)
    .seh_endprologue
    mov     r11, rcx
    movaps  xmm6, [r11 + 144]
    movaps  xmm7, [r11 + 160]
    movaps  xmm8, [r11 + 176]
    movaps  xmm9, [r11 + 192]
    movaps  xmm10, [r11 + 208]
    movaps  xmm11, [r11 + 224]
    movaps  xmm12, [r11 + 240]
    movaps  xmm13, [r11 + 256]
    movaps  xmm14, [r11 + 272]
    movaps  xmm15, [r11 + 288]
#else
    mov     r11, rdi
#endif
    mov     rbx, [r11 + 24]
    mov     rbp, [r11 + 40]
    mov     rsi, [r11 + 48]
    mov     rdi, [r11 + 56]
    mov     r12, [r11 + 96]
    mov     r13, [r11 + 104]
    mov     r14, [r11 + 112]
    mov     r15, [r11 + 120]
    mov     rax, [r11]
    mov     rdx, [r11 + 16]
    mov     rcx, [r11 + 128]
    mov     rsp, [r11 + 32]
    jmp     rcx
    STXLIB_END stxlib_exception_restore
#if !defined(_WIN32)
    .hidden stxlib_exception_restore
#endif

    STXLIB_ENTRY_NO_RETURN _Unwind_Resume, stxlib_exception_resume_from
    STXLIB_ENTRY_VISIBILITY(_Unwind_Resume)
    STXLIB_ENTRY_NO_RETURN stxlib_exception_rethrow_captured, stxlib_exception_rethrow_captured_from
    STXLIB_ENTRY_VISIBILITY(stxlib_exception_rethrow_captured)

#if defined(_WIN32)
    STXLIB_ENTRY_NO_RETURN __stx_throw, stxlib_exception_throw_from
    STXLIB_ENTRY_NO_RETURN __stx_rethrow, stxlib_exception_rethrow_from
#else
    STXLIB_ENTRY_NO_RETURN __cxa_throw, stxlib_exception_throw_from
    STXLIB_ENTRY_VISIBILITY(__cxa_throw)
    STXLIB_ENTRY_NO_RETURN __cxa_rethrow, stxlib_exception_rethrow_from
    STXLIB_ENTRY_VISIBILITY(__cxa_rethrow)

// The one entry that returns: its walk's result, in eax.
    STXLIB_ENTRY _Unwind_Backtrace, stxlib_exception_walk_from
    add     rsp, 344
    .cfi_def_cfa_offset 8
    ret
    STXLIB_END _Unwind_Backtrace
    STXLIB_ENTRY_VISIBILITY(_Unwind_Backtrace)
#endif

#endif

#if defined(__ELF__)
    .section .note.GNU-stack, "", @progbits
#endif
