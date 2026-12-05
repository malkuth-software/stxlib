// setjmp's half of setjmp and longjmp on aarch64-pc-windows-msvc, and the
// register restore longjmp ends with when no frame was recorded (jump.cpp).
// setjmp_x64.S is the x64 form.
//
// clang calls _setjmpex(buffer, frame) for setjmp(buffer) on this target,
// with the frame the caller's stack pointer at its entry
// (clang/lib/CodeGen/CGBuiltin.cpp, EmitMSVCRTSetJmp: on AArch64 the kind
// is _setjmpex and the second argument llvm.sponentry), which is that
// frame's establisher frame and so the target frame longjmp's unwind
// needs. _setjmp takes the same arguments and is the same code here.
//
// int _setjmpex(JumpBuffer* buffer, void* frame)   x0, x1
// Saves the nonvolatile state of the ARM64 convention (Microsoft Learn,
// "Overview of ARM64 ABI conventions": x19-x28, x29 the frame pointer, x30
// the link register, sp, d8-d15 (the low halves of v8-v15), and FPCR, a
// callee-saved control register; FPSR is saved with it) and returns 0. The
// buffer layout is jump.cpp's JumpBuffer for this target: the field order
// of the ARM64 jump buffer the system's longjmp unwind restores from
// (jump.cpp says why). A leaf that moves neither sp nor x30 needs no
// unwind entry: the ARM64 unwinder treats a function with no .pdata entry
// as a leaf returning to x30 (Learn, "ARM64 exception handling").

    .text

    .globl  _setjmp
    .def    _setjmp
    .scl    2
    .type   32
    .endef
    .globl  _setjmpex
    .def    _setjmpex
    .scl    2
    .type   32
    .endef
    .p2align 2
_setjmp:
_setjmpex:
    str     x1, [x0, #0]            // Frame: the frame longjmp unwinds to
    str     xzr, [x0, #8]           // Reserved
    stp     x19, x20, [x0, #16]
    stp     x21, x22, [x0, #32]
    stp     x23, x24, [x0, #48]
    stp     x25, x26, [x0, #64]
    stp     x27, x28, [x0, #80]
    stp     x29, x30, [x0, #96]     // Fp, Lr: Lr is where longjmp resumes
    mov     x2, sp
    str     x2, [x0, #112]          // Sp
    mrs     x2, fpcr
    mrs     x3, fpsr
    stp     w2, w3, [x0, #120]      // Fpcr, Fpsr
    stp     d8, d9, [x0, #128]
    stp     d10, d11, [x0, #144]
    stp     d12, d13, [x0, #160]
    stp     d14, d15, [x0, #176]
    mov     w0, #0
    ret

// void stxlib_msvc_longjmp_restore(const JumpBuffer* buffer, int value)
// Reloads the saved state and resumes after the _setjmpex call with VALUE
// (never 0; jump.cpp has made it 1) in w0. Used when no frame was recorded,
// so no frame between is unwound.
    .globl  stxlib_msvc_longjmp_restore
    .def    stxlib_msvc_longjmp_restore
    .scl    2
    .type   32
    .endef
    .p2align 2
stxlib_msvc_longjmp_restore:
    ldp     x19, x20, [x0, #16]
    ldp     x21, x22, [x0, #32]
    ldp     x23, x24, [x0, #48]
    ldp     x25, x26, [x0, #64]
    ldp     x27, x28, [x0, #80]
    ldp     x29, x30, [x0, #96]
    ldr     x2, [x0, #112]
    ldp     w3, w4, [x0, #120]
    msr     fpcr, x3
    msr     fpsr, x4
    ldp     d8, d9, [x0, #128]
    ldp     d10, d11, [x0, #144]
    ldp     d12, d13, [x0, #160]
    ldp     d14, d15, [x0, #176]
    mov     sp, x2
    mov     w0, w1
    br      x30
