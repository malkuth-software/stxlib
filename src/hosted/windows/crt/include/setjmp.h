/* setjmp.h for {x86_64,aarch64}-pc-windows-msvc (C17 7.13).
 *
 * Neither half comes from ucrtbase.dll: STXlib's C++ runtime supplies
 * _setjmp, _setjmpex and longjmp in each image (projects queue,
 * claude__windows-msvc-target.md, the owner table), so the buffer's layout
 * is the runtime's and no declaration here carries an import.
 *
 * setjmp expands to _setjmp, which clang recognises on this target and calls
 * with the frame as a second argument (clang 22.1.8, lib/CodeGen/
 * CGBuiltin.cpp, EmitMSVCRTSetJmp): _setjmp(buffer, frame address) on
 * x86_64, _setjmpex(buffer, stack pointer at entry) on aarch64. The frame
 * lets longjmp unwind the frames in between; the runtime documents what
 * that unwind runs.
 *
 * jmp_buf: 16 elements of 16 bytes, aligned to 16 (256 bytes). On x64 it
 * holds the nonvolatile state (Learn, "x64 calling convention",
 * "Callee/Caller saved registers": RBX, RBP, RDI, RSI, RSP, R12-R15 and
 * XMM6-XMM15) plus the resume address, the frame, MXCSR and the x87 control
 * word: 10 * 8 + 10 * 16 + 16 = 256 bytes at most. On arm64 (Learn,
 * "Overview of ARM64 ABI conventions": x19-x28, x29, x30, sp, d8-d15, FPCR)
 * plus the frame, a reserved word and FPSR it uses 192 bytes.
 */
#ifndef STXLIB_CRT_SETJMP_H
#define STXLIB_CRT_SETJMP_H

#include "stxlib_crt_common.h"

_STXLIB_CRT_BEGIN

typedef struct __declspec(align(16)) _SETJMP_FLOAT128 {
    unsigned long long Part[2];
} SETJMP_FLOAT128;

#define _JBLEN 16
typedef SETJMP_FLOAT128 _JBTYPE;
typedef _JBTYPE jmp_buf[_JBLEN];

int __cdecl _setjmp(jmp_buf environment);
_STXLIB_NORETURN void __cdecl longjmp(jmp_buf environment, int value);

_STXLIB_CRT_END

#define setjmp(environment) _setjmp(environment)

#endif /* STXLIB_CRT_SETJMP_H */
