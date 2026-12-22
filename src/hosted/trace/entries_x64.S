// The x64 entries of function tracing, for Linux and Windows. The compiler's
// pass (-fstx-trace) branches here only while tracing is on (engine.hpp).
// Every general register is kept, except that stx_trace_enter and
// stx_trace_leave_to go on through r11. The engine is compiled without
// vector registers, so those need no saving. The engine's calls realign the
// stack, since a function may be left with or without its frame.

#if defined(_WIN32)
#define STXLIB_BEGIN(name) .p2align 4; .globl name; .def name; .scl 2; .type 32; .endef; name: .seh_proc name
#define STXLIB_END(name) .seh_endproc
#else
#define STXLIB_BEGIN(name) .p2align 4; .globl name; .hidden name; .type name, @function; name: .cfi_startproc
#define STXLIB_END(name) .cfi_endproc; .size name, . - name
#endif

    .intel_syntax noprefix
    .text

.macro STXLIB_PUSH register
    push    \register
#if defined(_WIN32)
    .seh_pushreg \register
#else
    .cfi_adjust_cfa_offset 8
#endif
.endm

.macro STXLIB_POP register
    pop     \register
#if !defined(_WIN32)
    .cfi_adjust_cfa_offset -8
#endif
.endm

// rbp keeps the stack while it is realigned; the home area is Windows'.
.macro STXLIB_SAVE
    STXLIB_PUSH rbp
#if !defined(_WIN32)
    .cfi_offset rbp, -16
#endif
    STXLIB_PUSH rax
    STXLIB_PUSH rcx
    STXLIB_PUSH rdx
    STXLIB_PUSH rsi
    STXLIB_PUSH rdi
    STXLIB_PUSH r8
    STXLIB_PUSH r9
    STXLIB_PUSH r10
    STXLIB_PUSH r11
    mov     rbp, rsp
#if defined(_WIN32)
    .seh_setframe rbp, 0
    .seh_endprologue
#else
    .cfi_def_cfa_register rbp
#endif
    and     rsp, -16
    sub     rsp, 32
.endm

.macro STXLIB_RESTORE
    mov     rsp, rbp
#if !defined(_WIN32)
    .cfi_def_cfa_register rsp
#endif
    STXLIB_POP r11
    STXLIB_POP r10
    STXLIB_POP r9
    STXLIB_POP r8
    STXLIB_POP rdi
    STXLIB_POP rsi
    STXLIB_POP rdx
    STXLIB_POP rcx
    STXLIB_POP rax
    STXLIB_POP rbp
.endm

#if defined(_WIN32)
#define STXLIB_FIRST rcx
#define STXLIB_SECOND rdx
#else
#define STXLIB_FIRST rdi
#define STXLIB_SECOND rsi
#endif

// The stack pointer as the traced function had it: past the ten registers.
STXLIB_BEGIN(stx_trace_enter)
    STXLIB_SAVE
    lea     STXLIB_SECOND, [rbp + 80]
    mov     STXLIB_FIRST, r11
    call    stxlib_trace_entered
    STXLIB_RESTORE
    jmp     r11
STXLIB_END(stx_trace_enter)

STXLIB_BEGIN(stx_trace_leave)
    STXLIB_SAVE
    lea     STXLIB_FIRST, [rbp + 80]
    call    stxlib_trace_left
    STXLIB_RESTORE
    ret
STXLIB_END(stx_trace_leave)

STXLIB_BEGIN(stx_trace_leave_to)
    STXLIB_SAVE
    lea     STXLIB_FIRST, [rbp + 80]
    call    stxlib_trace_left
    STXLIB_RESTORE
    jmp     r11
STXLIB_END(stx_trace_leave_to)

// Called, so the function's own stack begins past the return address.
STXLIB_BEGIN(stx_trace_leave_frame)
    STXLIB_SAVE
    lea     STXLIB_FIRST, [rbp + 88]
    call    stxlib_trace_left_frame
    STXLIB_RESTORE
    ret
STXLIB_END(stx_trace_leave_frame)

#if defined(__ELF__)
    .section .note.GNU-stack, "", @progbits
#endif
