/* complex.h for {x86_64,aarch64}-pc-windows-msvc: C17 7.3's types as
 * Microsoft provides them (Learn, "C complex math support"): the complex
 * types are structures, _Dcomplex, _Fcomplex and _Lcomplex, not the _Complex
 * keyword's types, and _Cbuild, _FCbuild and _LCbuild build them (inline
 * here). The complex functions (cabs, cexp and the rest) are not declared:
 * nothing in the build calls them, and the C library does not define them.
 * In C++ libc++'s complex.h comes first.
 */
#ifndef STXLIB_CRT_COMPLEX_H
#define STXLIB_CRT_COMPLEX_H

#include "stxlib_crt_common.h"

_STXLIB_CRT_BEGIN

typedef struct _C_double_complex {
    double _Val[2];
} _Dcomplex;
typedef struct _C_float_complex {
    float _Val[2];
} _Fcomplex;
typedef struct _C_ldouble_complex {
    long double _Val[2];
} _Lcomplex;

_STXLIB_CRT_INLINE _Dcomplex __cdecl _Cbuild(double real, double imaginary) {
    const _Dcomplex result = {{real, imaginary}};
    return result;
}
_STXLIB_CRT_INLINE _Fcomplex __cdecl _FCbuild(float real, float imaginary) {
    const _Fcomplex result = {{real, imaginary}};
    return result;
}
_STXLIB_CRT_INLINE _Lcomplex __cdecl _LCbuild(long double real, long double imaginary) {
    const _Lcomplex result = {{real, imaginary}};
    return result;
}

#define _Complex_I _FCbuild(0.0f, 1.0f)
#define I _Complex_I

_STXLIB_CRT_END

#endif /* STXLIB_CRT_COMPLEX_H */
