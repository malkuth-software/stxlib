/* float.h for {x86_64,aarch64}-pc-windows-msvc: the Microsoft
 * floating-point control part (C17 7.7's limits are clang's).
 *
 * Include order (README.md): clang's resource float.h comes first and, on an
 * msvc target, includes the next float.h, this one. So this header adds only
 * the Microsoft names and never includes another float.h.
 *
 * Names, signatures and values: Learn, "_control87, _controlfp,
 * __control87_2" (the mask and value table), "_controlfp_s", "_statusfp,
 * _statusfp2" and "_clearfp". On x64 and arm64 the precision (_MCW_PC) and
 * infinity (_MCW_IC) controls are not supported (Learn); their names are declared for
 * code that spells them. The _SW_ status bits are the _EM_ bits (Learn,
 * "_statusfp"; crt/REFERENCES.md lists it as unconfirmed).
 */
#ifndef STXLIB_CRT_FLOAT_H
#define STXLIB_CRT_FLOAT_H

#include "stxlib_crt_common.h"

/* Denormal control. */
#define _MCW_DN 0x03000000u
#define _DN_SAVE 0x00000000u
#define _DN_FLUSH 0x01000000u
#define _DN_FLUSH_OPERANDS_SAVE_RESULTS 0x02000000u
#define _DN_SAVE_OPERANDS_FLUSH_RESULTS 0x03000000u

/* Interrupt exception masks. */
#define _MCW_EM 0x0008001Fu
#define _EM_INVALID 0x00000010u
#define _EM_DENORMAL 0x00080000u
#define _EM_ZERODIVIDE 0x00000008u
#define _EM_OVERFLOW 0x00000004u
#define _EM_UNDERFLOW 0x00000002u
#define _EM_INEXACT 0x00000001u

/* Infinity control (not on x64 or arm64). */
#define _MCW_IC 0x00040000u
#define _IC_AFFINE 0x00040000u
#define _IC_PROJECTIVE 0x00000000u

/* Rounding control. */
#define _MCW_RC 0x00000300u
#define _RC_CHOP 0x00000300u
#define _RC_UP 0x00000200u
#define _RC_DOWN 0x00000100u
#define _RC_NEAR 0x00000000u

/* Precision control (not on x64 or arm64). */
#define _MCW_PC 0x00030000u
#define _PC_24 0x00020000u
#define _PC_53 0x00010000u
#define _PC_64 0x00000000u

/* Status word bits (_statusfp, _clearfp). */
#define _SW_INEXACT 0x00000001u
#define _SW_UNDERFLOW 0x00000002u
#define _SW_OVERFLOW 0x00000004u
#define _SW_ZERODIVIDE 0x00000008u
#define _SW_INVALID 0x00000010u
#define _SW_DENORMAL 0x00080000u

/* The start-up control word _controlfp(0, 0) reads: round to nearest, 53-bit
 * precision, every exception masked (Learn, "_control87, _controlfp,
 * __control87_2"). */
#define _CW_DEFAULT (_RC_NEAR + _PC_53 + _EM_INVALID + _EM_ZERODIVIDE + _EM_OVERFLOW + _EM_UNDERFLOW + \
                     _EM_INEXACT + _EM_DENORMAL)

_STXLIB_CRT_BEGIN

/* The control word (libc/float_control.cpp): new = (current & ~mask) |
 * (new_value & mask); each returns, or stores, the word after the change.
 * _controlfp and _controlfp_s leave _EM_DENORMAL as it is; _control87 sets
 * it too. _controlfp_s takes only _MCW_DN, _MCW_EM and _MCW_RC in mask
 * (another bit is an invalid parameter); _controlfp and _control87 take
 * _MCW_IC and, on arm64, _MCW_PC and ignore them, and on x64 _MCW_PC is an
 * invalid parameter. */
_STXLIB_LIBC unsigned int __cdecl _controlfp(unsigned int new_value, unsigned int mask);
_STXLIB_LIBC unsigned int __cdecl _control87(unsigned int new_value, unsigned int mask);
_STXLIB_LIBC errno_t __cdecl _controlfp_s(unsigned int* current, unsigned int new_value,
                                          unsigned int mask);
/* The _SW_ status bits raised so far; _clearfp also clears them. */
_STXLIB_LIBC unsigned int __cdecl _statusfp(void);
_STXLIB_LIBC unsigned int __cdecl _clearfp(void);

_STXLIB_CRT_END


#endif /* STXLIB_CRT_FLOAT_H */
