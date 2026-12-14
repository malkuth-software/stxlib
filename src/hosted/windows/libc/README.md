# STXlib's C library for x86_64-pc-windows-msvc and aarch64-pc-windows-msvc

The C library every Windows image links statically (`stxlib_libc.lib`):
the functions `../crt/include` declares, over `kernel32.dll` alone. No image
imports `ucrtbase.dll`, an `api-ms-win-crt-*` forwarder or any other C
runtime DLL. `rand_s` loads `bcryptprimitives.dll` from System32 at its
first call (`ProcessPrng`). Built by `../own_runtime` (and by the
conformance suite, `tests/msvc_runtime`) from `CMakeLists.txt` here.

## Parts

| File | What it holds |
| --- | --- |
| `libc_internal.hpp` | the library's shared declarations: locks, the stream and descriptor helpers, the time conversions |
| `startup.cpp` | the C entries the startup shim calls (arguments, environment start, `_initterm`, the exit tables), `exit` and its family, `terminate`, `signal` and `raise`, `abort` |
| `errors.cpp` | `errno`, `_doserrno`, the Win32 error mapping, `strerror` and its family, invalid parameters (`__fastfail`), the library's locks |
| `memory.cpp`, `new_handler.cpp` | the heap over the process heap, `_aligned_malloc` and its family, `_callnewh` |
| `environment.cpp` | `getenv`, `_putenv` and their wide and secure forms over the process environment |
| `descriptors.cpp`, `files.cpp` | the `io.h` layer over handles, and the file-system functions (`stat`, `rename`, the find functions, temporary names) |
| `stdio.cpp`, `format.cpp` | streams, and the `__stdio_common_*` entries the headers' printf and scanf families call |
| `strings.cpp`, `text.cpp` | the string and wide-string functions outside the C++ runtime's string group |
| `conversions.cpp` | `strto*`, `ato*`, `itoa` and its family, `abs` and `div`, `qsort` and `bsearch`, `rand` |
| `ctype.cpp`, `multibyte.cpp`, `locale.cpp` | character classes, UTF-8 and UTF-16 conversions, the one locale |
| `time.cpp` | the 64-bit time functions, `strftime`, the time zone |
| `math.cpp`, `fenv.cpp` | C17 7.12 in double and float, and `fenv.h` |
| `process.cpp`, `conio.cpp` | threads, `system`, `spawn` and `exec`, and console input and output |
| `posix_names.cpp` | the POSIX names (`open`, `read`, `strdup`, ...), each forwarding to its underscore form |

`tools/windows_libcxx/check_crt_headers.py` checks that every function the
headers declare is defined here once (CTest `stxlib_crt_headers`).

## llvm-libc

The portable core is llvm-libc 23.1.7's, from the pinned LLVM source
(`STXLIB_LLVM_LIBC_SOURCE`), compiled in rather than called: header-only
parts (`shared/math`, `src/__support`, `src/stdio/printf_core` and
`scanf_core`, `src/time/strftime_core`, `src/stdlib/qsort_util.h`) and one
source, `src/time/time_utils.cpp`. Its names live in the namespace
`__llvm_libc_stxlib`; none of its C entry points is compiled. What each part
gives:

- math: every float function, and every double function but sinh, cosh,
  tanh, asinh, acosh, atanh, erf and erfc (written in `math.cpp`);
- `strtol` and its family, `strtod` and its family (narrow and wide);
- the printf core (conversions, widths, precisions, floating point) under
  `format.cpp`, which supplies `%ls` and `%lc` itself (llvm-libc assumes a
  32-bit `wchar_t`) and turns off `%n`, `%m` and llvm-libc's wide output;
- the scanf core under `format.cpp`;
- the strftime core under `time.cpp`, which supplies `%z` and `%Z`;
- `mktime`'s and `gmtime`'s calendar arithmetic (`time_utils.cpp`);
- `qsort`'s sort.

## Design

- **Heap:** the process heap. A block allocated in one image may be freed
  in another.
- **Per image:** `errno`, the descriptor table, the streams, the locale
  setting, signal handlers. Each image's library keeps its own, as
  Microsoft's static runtime does.
- **Per process:** the heap, the environment, the console.
- **Exit:** a DLL's `exit` hands over to the program's library through the
  function every image exports, `stxlib_libc_program_exit`, so the
  program's atexit functions run first and each DLL's run as it unloads.
- **Text:** narrow strings are UTF-8 everywhere (file names, the
  environment, the console, `mbstowcs`); `MB_CUR_MAX` is 4. A character
  beyond the basic plane is two `wchar_t` (a surrogate pair).
- **Descriptors** are binary: no CR LF translation. The console is the one
  translation (UTF-8 to UTF-16 and back).
- **Invalid parameters** end the process by `__fastfail`, as Microsoft's
  runtime does by default.
- **Locale:** one, C's, named "C"; `setlocale` accepts "C", "POSIX", "" and
  any UTF-8 name (".UTF-8", "en_US.utf8"). Character classes are the table
  Microsoft's C locale gives for 0-255 (crt/REFERENCES.md).
- **rand** is Microsoft's linear congruential generator, per thread, so a
  seeded sequence is the same.

## Where results differ from Microsoft's runtime

- **Math, by ulp class.** Float functions (llvm-libc) and the double
  functions from llvm-libc are correctly rounded in round-to-nearest: where
  Microsoft's were within an ulp, results change in the last bit. The six
  double hyperbolic functions (`math.cpp`, fdlibm's method) are within
  about 2 ulp. erf is within 0.8 ulp and erfc within 2.6 ulp (measured on a
  prototype in IEEE doubles against a 420-digit reference, not yet on the
  compiled library); `erfcf` is rounded from the double result (one float
  ulp at most). Exact operations (fabs, floor, ceil, trunc, round, fmod,
  remainder, frexp, ldexp, modf, copysign, nextafter, the classification
  functions) do not change. lgamma and tgamma are not provided.
- **printf:** `%p` prints `0x` and lowercase hex digits; `%n` is not
  supported (printed as written); the legacy wide-format option bit is
  ignored.
- **scanf:** the secure forms (`scanf_s` and its family) and the wide family
  are not provided; a secure-flagged call is an invalid parameter.
- **Time:** `asctime` keeps Microsoft's two-digit day; `strftime`'s `%c`,
  `%x` and `%X` print C's forms; the `TZ` environment variable is not read
  (the zone is Windows'); `mktime` ignores the input `tm_isdst`.
- **Text:** `mbrtowc` returns a character beyond the basic plane as the high
  surrogate (3 bytes) then the low one (1 byte, completing the 4-byte
  sequence); it returns `(size_t)-3` only when such a sequence was split
  across calls. `wcrtomb_s` returns `ERANGE` when the destination is too
  small instead of ending the process.
- **Processes:** a child started by `spawn`, `exec` or `system` inherits
  descriptors 0-2 as its standard handles (`STARTF_USESTDHANDLES`), not the
  whole descriptor table.
- **Not provided:** the `_mbs*` family, `_cprintf` and `_cscanf`,
  `aligned_alloc`, lgamma and tgamma.

## Open

- Each image's stdout is its own stream: two images writing to one console
  without flushing may interleave their buffered output.
- Hardware faults are not delivered as `SIGSEGV`, `SIGILL` or `SIGFPE`
  handlers.
