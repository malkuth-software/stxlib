# The managed safe-point plugin

An LLVM pass plugin (new pass manager) that compiles ManagedThread content
under the safe-point profile (`~/Developer/work/managed-thread/SAFEPOINTS.md`;
the user-facing account is GUI.Forms `docs/user/managed-threads.md`). Clang
loads it with `-fpass-plugin=stxlib_managed_safepoints.<so|dylib>`;
`stxlib_managed_profile(target)` (`cmake/StxlibManagedProfile.cmake`) adds
that flag and `-DSTXLIB_MANAGED_PROFILE=1` to a content target.

What each pass does is written at the top of `pass.cpp`. In short:

| Site | What the profile emits |
|---|---|
| loop, bounded and small (scalar evolution's maximum trip count times its cost within the interval) | nothing; its work counts toward the loop around it |
| innermost counted loop without calls | strip-mined: the poll once per strip, no extra branch inside |
| any other loop, or one around a polled loop | a poll before each latch's terminator |
| irreducible cycle | a poll at its header |
| function that calls | a poll at its entry |
| call to code not instrumented (declaration, interposable or indirect target outside the module's instrumented section) | foreign depth +1 around it, then a poll |
| call to a linkonce_odr or weak_odr definition | redirected to an internal instrumented copy |
| call to STXlib (`--managed-safepoints-aware`) | nothing: STXlib decides its own safe points |
| call to a declared boundary (`STXLIB_MANAGED_BOUNDARY`) | foreign depth +1 around it; the boundary is not instrumented |
| host lock call (`lock_table` in `pass.cpp`) | foreign_locks counts the held span |

Every instrumented function carries the attribute `"stxlib-managed"="1"`
and goes to the profile's section (ELF `stxlib_managed_text`, Mach-O
`__TEXT,__stxmanaged`, COFF `.text$stxmanaged_m`), so other modules, and the
runtime range check, can tell instrumented code from foreign code. The
runtime ABI the emitted code calls is `src/core/managed_poll.hpp`.

Options (`-mllvm` through clang, `; OPTIONS:` in a test):
`-managed-safepoints-interval=N` (default 16384 IR instructions between
polls), `-managed-safepoints-call-cost=N` (default 64),
`-managed-safepoints-aware=patterns`.

Refused: a call that must be bracketed and may unwind (an invoke; the
profile needs `-fno-exceptions`, STXC-EXC) and a bracketed musttail call.
There is no Windows plugin (clang-cl loads no plugins); STXlib's
`STXLIB_MANAGED_SAFEPOINTS` option is skipped there.

## Building

A project of its own against the LLVM of the clang that will load it (the
harness's 23.1.7). STXlib builds it as an external project when
`-DSTXLIB_MANAGED_SAFEPOINTS=ON`, finding `LLVM_DIR` beside the compiler
(`<clang>/../lib/cmake/llvm`) or from `STXLIB_MANAGED_SAFEPOINTS_LLVM_DIR`.

## Tests

The harness's LLVM ships no FileCheck, lit or opt, so `check.cpp` is a small
driver: `managed_safepoints_check tests/<name>.ll` runs both passes over the
file and checks the printed module against the file's `; CHECK:` lines (a
literal-substring subset of FileCheck: CHECK, CHECK-NEXT, CHECK-NOT,
CHECK-LABEL, EXPECT-ERROR, OPTIONS). Each `tests/*.ll` is one ctest
(`stxlib_managed_safepoints_<name>`), and `tests/clang_profile.cmake` runs
the plugin through clang on `tests/e2e_content.cpp`
(`stxlib_managed_safepoints_clang`).
