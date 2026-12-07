// longjmp, with _setjmp and _setjmpex (setjmp_x64.S, setjmp_arm64.S).
//
// On Windows longjmp unwinds: "In Microsoft C++ code on Windows, longjmp
// uses the same stack-unwinding semantics as exception-handling code"
// (Microsoft Learn, "longjmp"), so the frames it leaves run their __finally
// blocks and, under the frame handler, their C++ cleanups. When _setjmp
// recorded a frame (clang always passes one), longjmp starts a target
// unwind to that frame and the address after the _setjmp call with the
// status STATUS_LONGJUMP (Learn, "NTSTATUS Values") and the buffer as the
// record's one parameter; RtlUnwindEx calls each frame's handler with the
// unwind flags, then restores the target context.
//
// The restore: with STATUS_LONGJUMP, the system's context restore takes
// the nonvolatile registers, the stack pointer, the resume address and the
// floating-point control state from the jump buffer named in
// ExceptionInformation[0], in the layout below for each target, and
// returns the unwind's ReturnValue in the result register (RAX, x0). That
// is general knowledge, not documented on Learn; it is why JumpBuffer has
// the field order below, and the conformance suite's jump case confirms it
// against Microsoft's longjmp. The arm64 order (Frame, Reserved, X19-X28,
// Fp, Lr, Sp, Fpcr, Fpsr, D8-D15) is that of the ARM64 _JUMP_BUFFER the
// system restores from; it is not yet confirmed by a run on windows-arm64
// (the conformance suite's jump case is the check). Without a recorded
// frame (a null second argument), longjmp reloads the buffer directly and
// unwinds nothing.
//
// Compiled without exceptions.

#include "system_interim.h"

// std-rules: allow(setjmp) the declaration this file defines longjmp against
#include <setjmp.h>

#include "stxlib/types.hpp"

namespace stxlib::msvc_runtime {

namespace {

#if defined(_M_ARM64)

// The buffer _setjmpex fills (setjmp_arm64.S writes these offsets).
struct alignas(16) JumpBuffer final {
    u64 frame;
    u64 reserved;
    u64 x19_to_x28[10];
    u64 fp;
    u64 lr;
    u64 sp;
    u32 fpcr;
    u32 fpsr;
    u64 d8_to_d15[8];
};

static_assert(sizeof(JumpBuffer) == 192, "the arm64 jump buffer is 192 bytes, inside jmp_buf's 256");
static_assert(__builtin_offsetof(JumpBuffer, x19_to_x28) == 16, "setjmp_arm64.S writes X19 at 16");
static_assert(__builtin_offsetof(JumpBuffer, fp) == 96, "setjmp_arm64.S writes FP and LR at 96");
static_assert(__builtin_offsetof(JumpBuffer, sp) == 112, "setjmp_arm64.S writes SP at 112");
static_assert(__builtin_offsetof(JumpBuffer, fpcr) == 120, "setjmp_arm64.S writes FPCR and FPSR at 120");
static_assert(__builtin_offsetof(JumpBuffer, d8_to_d15) == 128, "setjmp_arm64.S writes D8 at 128");

// Where the jump resumes: the return address of the _setjmpex call.
u64 resume_address(const JumpBuffer& jump) noexcept {
    return jump.lr;
}

#else

// The buffer _setjmp fills (setjmp_x64.S writes these offsets).
struct alignas(16) JumpBuffer final {
    u64 frame;
    u64 rbx;
    u64 rsp;
    u64 rbp;
    u64 rsi;
    u64 rdi;
    u64 r12;
    u64 r13;
    u64 r14;
    u64 r15;
    u64 rip;
    u32 mxcsr;
    u16 x87_control;
    u16 spare;
    u8 xmm[10][16];
};

static_assert(sizeof(JumpBuffer) == 256, "jmp_buf holds 256 bytes");
static_assert(__builtin_offsetof(JumpBuffer, rip) == 80, "setjmp_x64.S writes RIP at 80");
static_assert(__builtin_offsetof(JumpBuffer, mxcsr) == 88, "setjmp_x64.S writes MXCSR at 88");
static_assert(__builtin_offsetof(JumpBuffer, xmm) == 96, "setjmp_x64.S writes XMM6 at 96");

// Where the jump resumes: the return address of the _setjmp call.
u64 resume_address(const JumpBuffer& jump) noexcept {
    return jump.rip;
}

#endif

} // namespace

} // namespace stxlib::msvc_runtime

extern "C" {

[[noreturn]] void stxlib_msvc_longjmp_restore(const void* buffer, int value);

// The signature is setjmp.h's (jmp_buf, with __declspec(noreturn) as there):
// on aarch64 the Windows headers reach setjmp.h first, and a definition that
// differs from that declaration does not compile.
// std-rules: allow(setjmp) this file implements longjmp for the platform; STXlib's own code never calls it
_STXLIB_NORETURN void __cdecl longjmp(jmp_buf environment, const int value) {
    const void* const buffer = static_cast<const void*>(environment);
    const stxlib::msvc_runtime::JumpBuffer& jump = *static_cast<const stxlib::msvc_runtime::JumpBuffer*>(buffer);
    // longjmp(buffer, 0) makes setjmp return 1 (C17 7.13.2.1p4).
    const int result = value == 0 ? 1 : value;
    if (jump.frame == 0) {
        stxlib_msvc_longjmp_restore(buffer, result);
    }
    EXCEPTION_RECORD record{};
    record.ExceptionCode = STATUS_LONGJUMP;
    record.ExceptionFlags = 0;
    record.NumberParameters = 1;
    record.ExceptionInformation[0] = reinterpret_cast<ULONG_PTR>(buffer);
    CONTEXT context{};
    void* const target_frame = reinterpret_cast<void*>(jump.frame);
    void* const target_ip = reinterpret_cast<void*>(stxlib::msvc_runtime::resume_address(jump));
    void* const returned = reinterpret_cast<void*>(static_cast<stxlib::uptr>(static_cast<stxlib::u32>(result)));
    RtlUnwindEx(target_frame, target_ip, &record, returned, &context, nullptr);
    // RtlUnwindEx returns only if the target frame is not on this stack.
    __fastfail(FAST_FAIL_FATAL_APP_EXIT);
}

} // extern "C"
