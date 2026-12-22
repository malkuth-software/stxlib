// The macro behind the arm64 funclet thunks, for thunks_arm64.S (C++ funclets)
// and funclet_arm64.S (an SEH __finally). thunks_arm64.S's head says why the
// parent's registers are loaded.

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
