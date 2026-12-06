/* math.h on {x86_64,aarch64}-pc-windows-msvc: the C library's math.h, the
 * end of the math.h chain on this target (no #include_next). The
 * declarations over ucrtbase.dll are in stxlib_math_ucrt.h beside this file;
 * the constants every target shares come from STXlib's math.h
 * (src/hosted/c_library/include/math.h), included by path after them, which
 * reaches no further math.h once the declarations are in.
 *
 * With libc++, <cmath> needs libc++'s math.h ahead of this one: libc++'s
 * reaches this header through #include_next, directly or through STXlib's
 * math.h, whichever of the two include directories comes first. */
#include "stxlib_math_ucrt.h"
#include "../../../c_library/include/math.h"
