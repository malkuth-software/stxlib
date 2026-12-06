// __chkstk, the stack probe, for x64 and, below, arm64.
//
// x64. Learn "x64 prolog and epilog": a function whose fixed allocation is 4 KiB
// or more (the guard page's size) calls __chkstk with the allocation's size
// in rax before subtracting it from rsp, so that the guard page below the
// committed stack is touched page by page and the stack grows; touching a
// page beyond the guard page instead raises an access violation. The probe
// must preserve every register except r10, r11 and the flags (the callers
// clang emits keep their arguments in rcx, rdx, r8 and r9 across the call)
// and leaves rsp unchanged.
//
// This one touches one byte in each 4 KiB page from the caller's stack
// pointer down to the new lowest address, in descending order, with a read
// (a read of the guard page is enough to commit it). It saves the two
// registers it uses and describes the pushes with SEH unwind directives,
// so that a stack overflow inside it unwinds correctly.
//
// On entry: [rsp] is the return address, rax the allocation in bytes. The
// caller's stack pointer before the call is rsp + 8; after the two pushes
// it is rsp + 24.
//
// arm64. Learn "Overview of ARM64 ABI conventions" ("Stack", __chkstk): a
// function that allocates more than a page calls __chkstk with the
// allocation divided by 16 in x15 before moving sp; the probe may change
// only x16, x17 and the flags, and leaves x15 and sp as they were (the
// caller multiplies x15 by 16 and subtracts it afterwards; LLVM 22.1.8
// AArch64FrameLowering.cpp, inlineStackProbe's Windows path, emits that
// sequence). The same walk as on x64, with a load into xzr as the touch. It
// moves neither sp nor x30, so it is a leaf and needs no unwind entry (the
// ARM64 unwinder returns to x30 from a function with no .pdata entry).

#if defined(__aarch64__)

__asm__(
    "\t.text\n"
    "\t.globl __chkstk\n"
    "\t.p2align 2\n"
    "\t.def __chkstk; .scl 2; .type 32; .endef\n"
    "__chkstk:\n"
    "\tlsl x16, x15, #4\n"
    "\tmov x17, sp\n"
    "1:\n"
    "\tcmp x16, #0x1000\n"
    "\tb.lo 2f\n"
    "\tsub x17, x17, #0x1000\n"
    "\tldr xzr, [x17]\n"
    "\tsub x16, x16, #0x1000\n"
    "\tb 1b\n"
    "2:\n"
    "\tsub x17, x17, x16\n"
    "\tldr xzr, [x17]\n"
    "\tret\n");

#else

__asm__(
    "\t.text\n"
    "\t.globl __chkstk\n"
    "\t.p2align 4\n"
    "\t.def __chkstk; .scl 2; .type 32; .endef\n"
    "\t.seh_proc __chkstk\n"
    "__chkstk:\n"
    "\tpushq %rcx\n"
    "\t.seh_pushreg %rcx\n"
    "\tpushq %rax\n"
    "\t.seh_pushreg %rax\n"
    "\t.seh_endprologue\n"
    "\tleaq 24(%rsp), %rcx\n"
    "1:\n"
    "\tcmpq $0x1000, %rax\n"
    "\tjb 2f\n"
    "\tsubq $0x1000, %rcx\n"
    "\ttestq %rcx, (%rcx)\n"
    "\tsubq $0x1000, %rax\n"
    "\tjmp 1b\n"
    "2:\n"
    "\tsubq %rax, %rcx\n"
    "\ttestq %rcx, (%rcx)\n"
    "\tpopq %rax\n"
    "\tpopq %rcx\n"
    "\tret\n"
    "\t.seh_endproc\n");

#endif
