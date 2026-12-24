#!/bin/sh
# Builds LLVM 23.1.7's libc++, libc++abi, libunwind and compiler-rt's
# builtins, static, and compiler-rt's asan, ubsan and tsan runtimes (the
# dylibs macOS sanitizer runs load; build_sanitizers.py), for macOS 14.0 (arm64 or x86_64) on Linux or Windows,
# against STXlib's generated macOS declarations only
# (src/hosted/macos/api, cmake/macos-from-linux.cmake in its bootstrap
# mode): no Apple header or library is read. The same configuration as
# template_harness's macOS runtimes (harness/runtime_recipe.py), static
# only: three separate archives, hermetic (hidden visibility), libc++abi on
# libunwind, no vendor availability annotations.
#
# Usage:
#   tools/macos_runtimes/build_runtimes.sh
#
# Environment (all optional but LLVM_SRC):
#   LLVM_SRC       llvm-project 23.1.7 source root (runtimes/, libcxx/,
#                  libcxxabi/, libunwind/, compiler-rt/); the release tarball
#                  llvm-project-23.1.7.src.tar.xz, sha256
#                  dad1251bcc0b96000c6dc68097b571b7de9794cb77c30c0adbd35d297de6923c
#   STXMAC_ARCH    arm64 or x86_64; default arm64
#   STXMAC_LLVM_BIN  LLVM 23.1.7's bin directory; default clang's on PATH
#   BUILD_DIR      the build tree; default .build/macos-runtimes-$STXMAC_ARCH/tree
#   PREFIX         the install prefix; default .build/macos-runtimes-$STXMAC_ARCH/prefix
#   JOBS           parallel jobs; default 8
#
# Result: $PREFIX/include/c++/v1 (with __config_site), $PREFIX/lib/libc++.a,
# libc++abi.a, libunwind.a and libclang_rt.osx.a,
# $PREFIX/lib/darwin/libclang_rt.{asan,ubsan,tsan}_osx_dynamic.dylib, and
# $PREFIX/share/licenses/llvm-runtimes. Logs beside the tree. Exit status is
# the first failing step's.
set -u
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
: "${LLVM_SRC:?set LLVM_SRC to the llvm-project 23.1.7 source root}"
STXMAC_ARCH=${STXMAC_ARCH:-arm64}
JOBS=${JOBS:-8}
BASE=$root/.build/macos-runtimes-$STXMAC_ARCH
BUILD_DIR=${BUILD_DIR:-$BASE/tree}
PREFIX=${PREFIX:-$BASE/prefix}
LOGS=$(dirname "$BUILD_DIR")/logs
mkdir -p "$LOGS" "$PREFIX/lib"
export STXMAC_ARCH
export STXMAC_RUNTIMES_PREFIX=
export STXMAC_WORK="$BUILD_DIR/stxmac"

for required in "$LLVM_SRC/runtimes/CMakeLists.txt" "$LLVM_SRC/compiler-rt/lib/builtins/CMakeLists.txt" \
        "$root/src/hosted/macos/api/include/stxmac/system.h"; do
    if [ ! -f "$required" ]; then
        echo "build_runtimes: missing $required" >&2
        exit 2
    fi
done

cmake -S "$LLVM_SRC/runtimes" -B "$BUILD_DIR" -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_TOOLCHAIN_FILE="$root/cmake/macos-from-linux.cmake" \
    -DCMAKE_INSTALL_PREFIX="$PREFIX" \
    -DLLVM_ENABLE_RUNTIMES="libcxx;libcxxabi;libunwind" \
    -DLLVM_INCLUDE_TESTS=OFF -DLLVM_INCLUDE_DOCS=OFF \
    -DLIBCXX_INCLUDE_TESTS=OFF -DLIBCXX_INCLUDE_BENCHMARKS=OFF -DLIBCXX_INCLUDE_DOCS=OFF \
    -DLIBCXXABI_INCLUDE_TESTS=OFF -DLIBUNWIND_INCLUDE_TESTS=OFF -DLIBUNWIND_INCLUDE_DOCS=OFF \
    -DLIBCXX_ENABLE_SHARED=OFF -DLIBCXXABI_ENABLE_SHARED=OFF -DLIBUNWIND_ENABLE_SHARED=OFF \
    -DLIBCXX_ENABLE_STATIC=ON -DLIBCXXABI_ENABLE_STATIC=ON -DLIBUNWIND_ENABLE_STATIC=ON \
    -DLIBCXX_HERMETIC_STATIC_LIBRARY=ON -DLIBCXXABI_HERMETIC_STATIC_LIBRARY=ON -DLIBUNWIND_HIDE_SYMBOLS=ON \
    -DLIBCXXABI_STATICALLY_LINK_UNWINDER_IN_STATIC_LIBRARY=OFF \
    -DLIBCXX_STATICALLY_LINK_ABI_IN_STATIC_LIBRARY=OFF \
    -DLIBCXXABI_USE_LLVM_UNWINDER=ON -DLIBCXX_CXX_ABI=libcxxabi \
    -DLIBCXX_ENABLE_VENDOR_AVAILABILITY_ANNOTATIONS=OFF \
    -DLIBCXX_INSTALL_MODULES=OFF \
    > "$LOGS/runtimes-configure.log" 2>&1
status=$?
echo "runtimes configure rc=$status (log $LOGS/runtimes-configure.log)"
if [ $status -ne 0 ]; then
    grep -E "CMake Error" -A6 "$LOGS/runtimes-configure.log" | head -40
    exit $status
fi

cmake --build "$BUILD_DIR" --parallel "$JOBS" -- -k 0 > "$LOGS/runtimes-build.log" 2>&1
status=$?
echo "runtimes build rc=$status errors=$(grep -c 'error:' "$LOGS/runtimes-build.log")"
grep -E "^FAILED:|error:" "$LOGS/runtimes-build.log" | head -40
if [ $status -ne 0 ]; then exit $status; fi

cmake --install "$BUILD_DIR" > "$LOGS/runtimes-install.log" 2>&1
status=$?
echo "runtimes install rc=$status"
if [ $status -ne 0 ]; then exit $status; fi

python3 -I "$here/build_builtins.py" --llvm-src "$LLVM_SRC" --arch "$STXMAC_ARCH" \
    --api "$root/src/hosted/macos/api" --work "$BUILD_DIR/builtins" --out "$PREFIX/lib/libclang_rt.osx.a" \
    ${STXMAC_LLVM_BIN:+--llvm-bin "$STXMAC_LLVM_BIN"} --jobs "$JOBS" > "$LOGS/builtins.log" 2>&1
status=$?
echo "builtins rc=$status (log $LOGS/builtins.log)"
if [ $status -ne 0 ]; then tail -30 "$LOGS/builtins.log"; exit $status; fi

python3 -I "$here/build_sanitizers.py" --llvm-src "$LLVM_SRC" --arch "$STXMAC_ARCH" \
    --api "$root/src/hosted/macos/api" --runtimes "$PREFIX" --work "$BUILD_DIR/sanitizers" --out "$PREFIX/lib/darwin" \
    ${STXMAC_LLVM_BIN:+--llvm-bin "$STXMAC_LLVM_BIN"} --jobs "$JOBS" > "$LOGS/sanitizers.log" 2>&1
status=$?
echo "sanitizers rc=$status (log $LOGS/sanitizers.log)"
if [ $status -ne 0 ]; then tail -60 "$LOGS/sanitizers.log"; exit $status; fi

licenses=$PREFIX/share/licenses/llvm-runtimes
mkdir -p "$licenses"
for component in libcxx libcxxabi libunwind compiler-rt; do
    cp "$LLVM_SRC/$component/LICENSE.TXT" "$licenses/$component-LICENSE.TXT"
done
for required in include/c++/v1/__config_site lib/libc++.a lib/libc++abi.a lib/libunwind.a lib/libclang_rt.osx.a \
        lib/darwin/libclang_rt.asan_osx_dynamic.dylib lib/darwin/libclang_rt.ubsan_osx_dynamic.dylib \
        lib/darwin/libclang_rt.tsan_osx_dynamic.dylib; do
    if [ ! -f "$PREFIX/$required" ]; then
        echo "build_runtimes: $PREFIX lacks $required" >&2
        exit 3
    fi
done
echo "build_runtimes: done, $PREFIX"
