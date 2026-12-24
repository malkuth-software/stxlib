# Building STXlib

STXlib is a CMake project in C++20, built with clang (LLVM 23) and Ninja.
Most programs do not build it themselves: stx fetches and builds STXlib at
the commit its `stxlib.lock` pins, and its install carries STXlib's
libraries, headers and licences for consumers such as GUI.Forms.

## Native build

The Linux CI job installs clang 23 and libc++ 23 and configures with
libc++ (its Debug leg shown, without the sanitizer flags of the other
legs):

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug \
      -DCMAKE_CXX_FLAGS=-stdlib=libc++ -DCMAKE_EXE_LINKER_FLAGS=-stdlib=libc++ \
      -DCMAKE_SHARED_LINKER_FLAGS=-stdlib=libc++
cmake --build build --parallel 4
```

`-DSTXLIB_TESTS` chooses whether the tests and proof harnesses are built,
and `-DSTXLIB_EXCEPTIONS=OFF` leaves out the exception recorder, which
only consumers built with exceptions need. CI runs the tests
through `tools/ci_ctest.py`, which runs every tree's ctest.
`.github/workflows/ci.yml` has every leg.

Calls between STXlib's exported functions bind directly on every platform
(`-fno-semantic-interposition` on ELF shared builds), and interposing
STXlib's symbols is unsupported.

## macOS

STXlib supports macOS 15 and later (deployment target 15.0 or above),
which is what CI builds it for: STXlib's own CI has no macOS leg, and stx's
macOS legs (`stx-vorbis.yml`, `stx-conv.yml`, `stx-packages.yml`) build it
on `macos-15` runners for that runner's macOS. Apple's libc++ marks the
floating-point `std::from_chars` unavailable before macOS 26, so for an
earlier deployment target `stxlib::text` reads reals with its own reader
(`src/algorithms/numeric_text_real.hpp`), which gives `std::from_chars`'s
results and is checked against it in `stxlib_numeric_text_tests` wherever
both exist. Raising the minimum means changing those runners with it.

## Emscripten

The Emscripten family (owner decision 2026-11-15, in 1.0 after M3; for
GUI.Forms' web host) builds with emsdk 7.0.3 through
`cmake/emscripten.cmake`, for wasm32 (owner decision 2026-11-15; no
`-m64`, as GUI.Forms' cp34 sets none). wasm32 is STXlib's one 32-bit
target; the pointer-width audit is in `proofs/REPORT.md`. Configure, build
and test (Node runs each test; the toolchain's platform file names it as
the emulator):

```sh
cmake -S . -B build-web -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_TOOLCHAIN_FILE=cmake/emscripten.cmake \
      -DSTXLIB_EMSDK=/path/to/emsdk
cmake --build build-web
ctest --test-dir build-web --output-on-failure
```

Options: `STXLIB_EMSCRIPTEN_FILESYSTEM` (`js`, MEMFS and IDBFS, the
default; or `wasmfs`, memory and OPFS), `STXLIB_EMSCRIPTEN_POOL_SIZE` (the
pthread pool, 8), `STXLIB_EMSCRIPTEN_EXIT_RUNTIME` (on in test builds, off
for pages). The main thread's stack is 4 MiB (`STACK_SIZE`, the size
STXlib gives the threads it starts; Emscripten's own 64 KiB overflows into
static data unguarded), and test builds link `STACK_OVERFLOW_CHECK=2`.
`stxlib_state` is static there; the allocator is stx_minmallocpp, as
elsewhere (`STXLIB_ALLOCATOR=host` is admitted, with the ownership tags on).
CI: a web job is added after the first green web run on the M4; it will
run the three commands above after installing emsdk 7.0.3 (`emsdk install
7.0.3 && emsdk activate 7.0.3`), once per file system. What a page provides is in
`capabilities.hpp`; web storage and its durability per volume in `web.hpp`.
