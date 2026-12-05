/* math.h on {x86_64,aarch64}-pc-windows-msvc: STXlib's math.h, the one every target
 * uses (src/hosted/c_library/include/math.h). This directory is the C
 * library's on this target, so the name is found here; the header itself,
 * with the constants every target shares, lives with the C library's
 * common headers, and this target's declarations over ucrtbase.dll are in
 * stxlib_math_ucrt.h beside this file. */
#include "../../../c_library/include/math.h"
