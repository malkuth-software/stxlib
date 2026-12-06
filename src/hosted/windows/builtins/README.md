# Compiler builtins for x86_64-pc-windows-msvc and aarch64-pc-windows-msvc

The compiler-rt builtins the build needs, defined here because the own
runtime links no compiler-rt (src/hosted/windows/own_runtime archives every
source of this folder as stxlib_windows_builtins.lib):

- `int128_division.c`: `__divti3`, `__modti3`, `__udivti3`, `__umodti3`.
  A division of two run-time `__int128` values calls them: stx_btree's
  `ExactCost` (search_weights.hpp) and the platform tests' 128-bit pacing
  check. The Windows run of 2026-12-03 linked stxlib_platform_tests and
  stxlib_btree_optimal_tree_tests with `__divti3` undefined. Covered by
  stxlib_platform_tests' `int128_division`.

The measurement below predates those two programs' 128-bit divisions.

Measured 2026-11-17 on the stock MSVC-environment build of GUI.Forms
22cb45f59, stx 91dd981 and STXlib 4d1ae28, and on the libc++ 22.1.8 built
by `tools/windows_libcxx/build_libcxx.sh`: the undefined symbols of every
object (`llvm-nm -u`), less the symbols any of them defines, less the names
`ucrtbase.dll` exports, the Windows API, vcruntime's EH and RTTI entries and
operator new and delete, leave no compiler-rt name (`__udivti3`,
`__muloti4`, `__floattidf` and the like): clang inlines every 128-bit
operation and every conversion these sources use on x86_64.

aarch64-pc-windows-msvc (owner, 2026-12-05, windows-arm64 study) builds the
same sources, and int128_division.c is plain C for either target. The
measurement above was not repeated for arm64: a compiler-rt name clang calls
there and not on x64 would show as an undefined symbol in the first
windows-arm64 link, and belongs in this folder.

Two compiler-support symbols remain and are not compiler-rt's on this
target: `__chkstk` (the stack probe for frames over a page) and `_fltused`
(the floating-point marker). Visual C++ supplies them from its static C
runtime library; here STXlib's runtime or startup shim must define them.
Which of the two owns them is an open decision.

Rerun the measurement whenever the compiler, a source pin or an
optimisation flag changes; a new builtin goes here with the source of its
definition.
