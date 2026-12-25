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

## Two forms

- **Plugin:** `stxlib_managed_safepoints.<so|dylib>`, loaded with
  `-fpass-plugin=`; on for every unit it compiles. For a clang we did not
  build. There is no Windows plugin (clang loads pass plugins unreliably
  there).
- **Built in:** the same sources as LLVM's static extension
  (`llvm/CMakeLists.txt`: `add_llvm_pass_plugin(StxlibManagedSafepoints)`
  with `LLVM_STXLIBMANAGEDSAFEPOINTS_LINK_INTO_TOOLS=ON`, added to an LLVM
  build as an external project). Clang, opt and the LTO backends (lld's)
  run it; it is on in units given `-mllvm -managed-safepoints-enable`. Our
  toolchain packages (toolchain-cache's `llvm/<release>/recipe`, every host,
  Windows included) build it this way, so no plugin is needed where we
  build the compiler. `stxlib_managed_profile` probes for it and prefers
  it.

## LTO

BoundariesPass tags each definition of a profiled unit
`"stxlib-managed-pending"`; SafepointsPass instruments exactly the tagged
functions and drops every tag, so each function is instrumented once in
any pipeline. The pass is registered at the end of every unit's pipeline
(pre-link ones included), of ThinLTO's backend and of full LTO; built in,
it joins those pipelines only under `-managed-safepoints-enable`, so
without the switch every pipeline is LLVM's own.
`-managed-safepoints-lto=prelink` (the default) instruments in the
compiler; `=backend` leaves the tags for the LTO backend, which then must
run the pass (the built-in form; `STXLIB_MANAGED_PROFILE_LTO_BACKEND`, which
also hands the linker `-managed-safepoints-enable`: `/mllvm:` for lld-link,
`-mllvm` for ld.lld and ld64). In
a backend, an untagged definition is code from an unprofiled unit, and a
call to it is foreign.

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
CHECK-LABEL, EXPECT-ERROR, OPTIONS; PIPELINE runs a named `-passes=`
pipeline with the passes at their extension points, as `lto_*.ll` do for
the ThinLTO and full-LTO pre-link and backend pipelines). Each
`tests/*.ll` is one ctest
(`stxlib_managed_safepoints_<name>`), and `tests/clang_profile.cmake` runs
the plugin through clang on `tests/e2e_content.cpp`
(`stxlib_managed_safepoints_clang`).
