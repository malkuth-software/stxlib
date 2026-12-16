# STXlib's C library headers for x86_64-pc-windows-msvc and aarch64-pc-windows-msvc

The C headers that GUI.Forms, stx, STXlib and libc++ 23.1.7 need on
Windows, written clean-room (REFERENCES.md lists every source and probe).
They declare STXlib's own C library (`src/hosted/windows/libc`, linked
statically into every image as `stxlib_libc.lib`), which imports
`kernel32.dll` only (`rand_s` loads `bcryptprimitives.dll` from System32
when first called, and ntdll's `RtlDllShutdownInProgress` is found by name):
no image imports
`ucrtbase.dll` or an `api-ms-win-crt-*` forwarder. No Windows SDK, Visual
C++ or MinGW header or library is used. The declarations keep the
signatures and the ABI Microsoft's runtime gave them (the probes in
REFERENCES.md), so objects compiled against these headers before the C
library existed link unchanged.

## Contents

- `include/`: the headers. `assert.h`, `corecrt_startup.h`, `ctype.h`,
  `complex.h`, `conio.h`, `direct.h`, `eh.h` (C++ only), `errno.h`,
  `fcntl.h`, `fenv.h`, `float.h` (the Microsoft control part only),
  `inttypes.h`, `io.h`, `locale.h`, `malloc.h`, `math.h`, `process.h`,
  `setjmp.h`, `share.h`, `signal.h`, `stdio.h`, `stdlib.h`, `string.h`,
  `sys/locking.h`, `sys/stat.h`, `sys/timeb.h`, `sys/types.h`,
  `sys/utime.h`, `time.h`, `uchar.h`, `wchar.h`, `wctype.h`, and
  `stxlib_crt_common.h` (the target check, the linkage macros and the shared
  types).
- `REFERENCES.md`: sources, probe results and what is unconfirmed.

`_STXLIB_LIBC` marks a function the C library defines, `_STXLIB_LIBC_POSIX`
a POSIX name it defines (`open` beside `_open`). Both expand to nothing: the
library is static. `tools/windows_libcxx/check_crt_headers.py` checks that
every such declaration is defined once in `libc/*.cpp`;
`gen_math_header.py` generates `math.h`'s declarations
(`stxlib_math_windows.h`).

## Include order and compiler

`-nostdinc`, then clang's resource headers, then `include/`, then STXlib's
Windows API headers (`src/hosted/windows/api/include`). `stdint.h`,
`stddef.h`, `limits.h`, `float.h`, `stdarg.h`, `stdbool.h` and `stdalign.h`
are clang's own; clang's `float.h` includes `include/float.h`, which adds
`_controlfp`, `_controlfp_s`, `_control87`, `_statusfp`, `_clearfp`, `_CW_DEFAULT` and the `_MCW_` set
(defined in `libc/float_control.cpp`). The target must be x86_64-pc-windows-msvc or aarch64-pc-windows-msvc (LLP64, 16-bit
`wchar_t`, `long double` equal to `double`); any other target is an error.

Neither `_DLL` nor `_MT` is needed or read: nothing is imported, and
nothing emits a default-library directive. Pass no `-fms-runtime-lib` (in CMake, set
`CMAKE_MSVC_RUNTIME_LIBRARY` to an empty string), or Microsoft's
`msvcrt.lib` is named in every object.

## What the C library does not define

Declared here, defined by other parts of STXlib:

- the startup shim (exit table): `atexit`, `at_quick_exit`, `_onexit`;
- the runtime: the string group (`memchr`, `memcmp`, `memcpy`, `memmove`,
  `memset`, `strchr`, `strrchr`, `strstr`, `wcschr`, `wcsrchr`, `wcsstr`),
  `_setjmp` and `longjmp` (clang passes the frame address as a second
  argument on x86_64), and `unexpected`, `set_unexpected`,
  `_get_unexpected`.

libc++ defines `mbsnrtowcs` and `wcsnrtombs` on Windows itself.

Supplied inline over the library's entries, as Microsoft's headers do: the
printf and scanf families (over `__stdio_common_*`), `stdin`, `stdout`,
`stderr`, `errno`, `MB_CUR_MAX`, `_sys_nerr`, the time functions (over the
64-bit entries), `fileno`, `fdopen`, `hypotf`, `fabsf`, `frexpf`, `ldexpf`,
`modff`, every `long double` function, `wmemchr` and the other `wmem*`
functions, and `mbsinit`. Each header's opening comment says how.

## POSIX names

The headers declare Microsoft's oldnames set (`open`, `read`, `fileno`,
`stat`, `fstat`, `strdup`, `getcwd`, `spawnv` and the rest), unless
`_CRT_DECLARE_NONSTDC_NAMES` is defined as 0. Each is a function of its own
that forwards to its underscore form; `stat`, `fstat`, `utime`, `ftime` and
`strcmpi` forward to `_stat64i32`, `_fstat64i32`, `_utime64`, `_ftime64`
and `_stricmp`, the forms with a 64-bit `time_t`. `_stati64` and
`_fstati64` are macros for `_stat64` and `_fstat64`.

The POSIX data names (`daylight`, `timezone`, `tzname`, `environ`) are not
declared. Use `_get_daylight` and the other accessors, or the `_daylight`
macros.

## Not provided

`aligned_alloc` (use `_aligned_malloc`), the `_mbs*` multibyte-string
family, `conio.h`'s formatted console input and output (`_cprintf`,
`_cscanf`), the secure scanf forms (`scanf_s` and its family) and the wide
scanf family. What the library does differently from Microsoft's runtime is
listed in `../libc/README.md`.

## libc++

`tools/windows_libcxx/build_libcxx.sh` builds static libc++ 23.1.7 with
`LIBCXX_NO_VCRUNTIME=ON` against these headers; its opening comment lists
what the result leaves to STXlib's runtime and startup shim.
