/* STXlib's C library headers for {x86_64,aarch64}-pc-windows-msvc: the shared base.
 *
 * Every header in this folder declares functions of STXlib's own C library
 * (src/hosted/windows/libc, linked statically into every image as
 * stxlib_libc.lib), or small inline forms over them where Microsoft's C
 * runtime offers a function only under another name. The names and shapes
 * are Microsoft's C runtime's, so that libc++, the startup shim and sources
 * written for Visual C++ compile unchanged. Sources: the C standard (C17)
 * for the standard names, and Microsoft Learn's CRT reference for the
 * Microsoft names; values Learn does not state were observed from
 * Microsoft's ucrtbase.dll when these headers were first written over it
 * (REFERENCES.md, which also says which probe established each value), and
 * the library keeps them. Clean room: no Windows SDK, Visual C++ or UCRT
 * header source, Wine, ReactOS or mingw-w64 was read.
 *
 * Target facts this folder relies on:
 * - LLP64: int and long are 32 bits, long long and pointers 64 bits;
 * - wchar_t is 16 bits and holds UTF-16 code units; wint_t is 16 bits;
 * - long double has double's representation (64 bits), so every long double
 *   function is an inline form over the double one, with no rounding change;
 * - x64 and arm64 each have one calling convention; __cdecl is spelled for documentation and
 *   ignored by the compiler;
 * - time_t is 64 bits: every time function is the 64-bit form.
 *
 * Linkage: every function is an ordinary external function of the image
 * that calls it; nothing is imported from a DLL. The library's state is per
 * image (as with Microsoft's static C runtime), except the heap, the
 * environment and the console, which are the process's (libc/README.md).
 * Neither _DLL nor _MT changes anything here.
 */
#ifndef STXLIB_CRT_COMMON_H
#define STXLIB_CRT_COMMON_H

#if !defined(_WIN64) || !(defined(__x86_64__) || defined(__aarch64__)) || !defined(_MSC_VER) || defined(__MINGW32__)
#error "STXlib's C library headers are for x86_64-pc-windows-msvc and aarch64-pc-windows-msvc only"
#endif

/* clang's own stddef.h: size_t, ptrdiff_t, wchar_t, NULL, max_align_t. */
#include <stddef.h>
/* va_list alone (clang's stdarg.h under __need_va_list, without va_start):
 * against the MSVC headers every C library header makes va_list visible,
 * and C code declares its own v* functions after stdio.h alone (observed). */
#define __need_va_list
#include <stdarg.h>

#ifdef __cplusplus
#define _STXLIB_CRT_BEGIN extern "C" {
#define _STXLIB_CRT_END }
#define _STXLIB_CRT_NOTHROW noexcept
#else
#define _STXLIB_CRT_BEGIN
#define _STXLIB_CRT_END
#define _STXLIB_CRT_NOTHROW
#endif

/* A function of STXlib's C library. */
#define _STXLIB_LIBC
/* A function that ends the program and never returns. */
#define _STXLIB_NORETURN __declspec(noreturn)
/* The header's own inline form of a function the library defines under
 * another name (or not at all, for long double). Internal linkage in C, so every
 * translation unit keeps its own copy and no symbol is exported. */
#ifdef __cplusplus
#define _STXLIB_CRT_INLINE inline
#else
#define _STXLIB_CRT_INLINE static __inline
#endif

/* Learn, "Standard types" and "errno_t". */
typedef int errno_t;
typedef unsigned short wint_t;
typedef unsigned short wctype_t;
typedef long long __time64_t;
typedef long long time_t;
typedef size_t rsize_t;
typedef __INTPTR_TYPE__ intptr_t;
typedef __UINTPTR_TYPE__ uintptr_t;

/* The locale object (Learn, "_create_locale"): opaque here; only its
 * pointer crosses the boundary (libc/locale.cpp defines it). */
typedef struct stxlib_locale* _locale_t;

#ifndef _TRUNCATE
/* Learn, "_TRUNCATE": the count argument of the _s functions asking for a
 * truncating copy. */
#define _TRUNCATE ((size_t)-1)
#endif

/* A POSIX name of a Microsoft C runtime function (open for _open): Microsoft
 * documents both and deprecates the POSIX one (Learn, "Compatibility" and
 * each function's page). The library defines the POSIX name as a function
 * forwarding to the Microsoft one (libc/posix_names.cpp). Declared unless
 * _CRT_DECLARE_NONSTDC_NAMES is defined to 0. */
#define _STXLIB_LIBC_POSIX
#ifndef _CRT_DECLARE_NONSTDC_NAMES
#define _CRT_DECLARE_NONSTDC_NAMES 1
#endif
/* The 32-bit time type the *32 functions take (Learn, "time, _time32, _time64"). */
typedef long __time32_t;

#endif /* STXLIB_CRT_COMMON_H */
