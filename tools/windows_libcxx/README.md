# tools/windows_libcxx

libc++ 23.1.7 for x86_64-pc-windows-msvc (or aarch64-pc-windows-msvc, TARGET) against STXlib's own C and Windows
API headers (`src/hosted/windows/crt/include`, `src/hosted/windows/api/include`).

| File | What it is |
|---|---|
| `build_libcxx.sh`, `toolchain.cmake` | build static libc++ with `LIBCXX_CXX_ABI=vcruntime` and `LIBCXX_NO_VCRUNTIME=ON` (STXlib's `tools/windows_own_runtime.py` runs it in STXlib's Windows CI, GUI.Forms' `tools/own_runtime.py` in GUI.Forms') |
| `api_gaps.h` | Windows API names libc++'s own build needs that the API headers lack yet |
| `check_crt_headers.py`, `gen_math_header.py` | the C library's definition check (every declared C function defined once in `src/hosted/windows/libc`) and `stxlib_math_windows.h`'s generated block (the declarations STXlib's `math.h` includes) |
| `flags.cmake`, `test_flags.cmake` | libc++'s own standard (C++26 at 23.1.7) spelled for clang++, the GNU driver: libc++ takes any compiler that simulates MSVC for clang-cl and adds `/std:c++latest`; the toolchain rewrites it and fails the configuration on any `/std:` under the GNU driver or any "latest" standard |
| `__config_site` | that build's `__config_site`, written out (below) |

## The Windows `__config_site`

The libc++ headers that `build_libcxx.sh` installs equal any other 23.1.7
header tree except `__config_site`, the one file CMake writes from the build's
options. `__config_site` here is that file for this build: Homebrew llvm@23's,
value for value, except four lines (its header comment names them):
`_LIBCPP_DISABLE_VISIBILITY_ANNOTATIONS` (a static-only Windows libc++),
`_LIBCPP_HAS_VENDOR_AVAILABILITY_ANNOTATIONS 0`, `_LIBCPP_NO_VCRUNTIME` and
the std::thread PSTL backend.

A tree of symbolic links to Homebrew's `include/c++/v1` with this file in
place of Homebrew's is a libc++ prefix GUI.Forms' `llvm-windows-msvc-own.cmake`
accepts as `GUI_FORMS_LIBCXX_PREFIX` for compiling, not linking (it has no
`lib/`). template_harness `harness/win_syntax_check.py` builds that overlay on a
Mac and runs the Windows sources through `clang++ -fsyntax-only`, so a
`_WIN32` branch fails before CI does. Nothing builds or links with it.

When the pinned LLVM release changes, take the new release's Homebrew
`__config_site` and apply the same four changes; compare with a CI build's
installed `include/c++/v1/__config_site` when one is at hand.
